// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::iommu {
enum class QueueSpace { ready, busy, invalid };

inline constexpr unsigned descriptor_bytes = 16;
inline constexpr unsigned intel_queue_bytes = 4096;
inline constexpr unsigned amd_queue_order = 9; // Linux AMD-Vi: 512 entries per hardware ring.
inline constexpr unsigned amd_queue_bytes = (1u << amd_queue_order) * descriptor_bytes;
inline constexpr unsigned retirement_reserve = 16;

// The hardware rings leave one entry empty. Callers hold submission
// serialization from this check through their bounded batch.
constexpr QueueSpace queue_space(unsigned bytes, uint64_t head, uint32_t tail, unsigned wanted,
                                 unsigned reserve) {
    if (bytes < 2 * descriptor_bytes || (bytes & (bytes - 1)))
        return QueueSpace::invalid;
    const unsigned capacity = bytes / descriptor_bytes - 1;
    if (head >= bytes || tail >= bytes || ((head | tail) & (descriptor_bytes - 1)) || !wanted ||
        wanted > capacity || reserve > capacity - wanted) {
        return QueueSpace::invalid;
    }
    const unsigned used = ((tail - unsigned(head)) & (bytes - 1)) / descriptor_bytes;
    return capacity - used >= wanted + reserve ? QueueSpace::ready : QueueSpace::busy;
}
}
