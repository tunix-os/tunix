#pragma once
#include <kernel/pci.hpp>
#include <kernel/iommu_takeover.hpp>

namespace kernel::device {
// Read-only state capture used to qualify the reviewed physical provider.
void survey_n100_controller(const pci::Function&, pci::Config);
}

namespace kernel::platform::azw_n100 {
bool matches_inventory(const pci::Inventory&);
bool prepare_handoff(iommu::TakeoverPlan&, pci::Config);
void report_handoff_obligations(const acpi::IoFirmware&);
}
