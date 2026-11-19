#pragma once
#include <stdint.h>

namespace kernel::cache {
/// Per-device watermarks; inputs come from the validated runtime catalog.
struct DirtyLimits {
    unsigned background, hard;
};

constexpr DirtyLimits dirty_limits(unsigned budget, unsigned hard_percent,
                                   unsigned background_percent, unsigned device_cap) {
    const auto percent = uint64_t(budget) * hard_percent / 100;
    const auto hard = percent < device_cap ? percent : device_cap;
    const auto background = uint64_t(budget) * background_percent / 100;
    return {unsigned(background < hard ? background : hard - 1), unsigned(hard)};
}

/// Monotonic delay from zero below the soft watermark to the configured cap.
constexpr uint64_t dirty_pause(unsigned dirty, DirtyLimits limits, uint64_t maximum_ns) {
    if (dirty <= limits.background || !maximum_ns)
        return 0;
    if (dirty >= limits.hard)
        return maximum_ns;
    return 1 + (maximum_ns - 1) * (dirty - limits.background) / (limits.hard - limits.background);
}

/** Demand-driven descriptor growth. Free RAM above the reserve is available to
 * the cache; descriptors are provisioned only as existing slots fill. Returning
 * frames under pressure is independent of the descriptor high-water mark. */
constexpr unsigned pressure_budget(uint64_t free, unsigned frames, unsigned current,
                                   unsigned ceiling, unsigned reserve) {
    if (free <= reserve || frames + uint64_t(current / 4) < current)
        return current < ceiling ? current : ceiling;
    const uint64_t headroom = free - reserve;
    const uint64_t step = current / 4 < 128 ? 128 : current / 4;
    const uint64_t target = current + (headroom < step ? headroom : step);
    return target < ceiling ? unsigned(target) : ceiling;
}
}
