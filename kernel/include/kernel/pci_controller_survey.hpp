#pragma once
#include <kernel/iommu_scope.hpp>

namespace kernel::device {
/// Read-only survey of a discovered requester and its scoped firmware reservations.
void survey_controller_configuration(const pci::Inventory&, size_t index, pci::Config,
                                     const iommu::ReservedMemory*, size_t count);
}
