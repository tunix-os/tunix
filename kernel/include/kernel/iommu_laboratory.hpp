#pragma once
#include <kernel/pci.hpp>

namespace kernel::iommu {
// Explicit opt-in boot fixture, never a physical assignment entry point.
bool test_q35(pci::Config, const pci::Inventory&, const acpi::Ecam&);
}
