#pragma once
#include <stdint.h>

namespace kernel::cache {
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
