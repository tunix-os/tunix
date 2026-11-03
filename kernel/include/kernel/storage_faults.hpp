#pragma once
#include <kernel/iommu.hpp>

namespace kernel::block {
/** Central dispatch for boot-owned storage transports; no independent authority. */
bool owns_engine(const iommu::Engine&);
bool fault(iommu::Engine&, uint16_t requester);
void contain(iommu::Engine* = nullptr);
}
