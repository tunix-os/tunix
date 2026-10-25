#pragma once
#include <stdint.h>

namespace kernel::iommu {
enum class QueueSpace { ready, busy, invalid };

// A 4-KiB ring of 16-byte descriptors leaves one entry empty. Callers hold
// submission serialization from this check through their bounded batch.
constexpr QueueSpace queue_space(uint64_t head, uint32_t tail, unsigned wanted, unsigned reserve) {
    if (head >= 4096 || tail >= 4096 || ((head | tail) & 15) || !wanted || wanted > 255 ||
        reserve > 255 - wanted) {
        return QueueSpace::invalid;
    }
    const unsigned used = ((tail + 4096 - unsigned(head)) & 4095) / 16;
    return 255 - used >= wanted + reserve ? QueueSpace::ready : QueueSpace::busy;
}
}
