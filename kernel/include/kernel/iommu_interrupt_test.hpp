#pragma once
#include <kernel/iommu.hpp>

namespace kernel::iommu {
bool test_interrupts(Engine&, const Scope*, const acpi::Ecam&, const pci::Function* const[2],
                     memory::DeviceMapping*);
}
