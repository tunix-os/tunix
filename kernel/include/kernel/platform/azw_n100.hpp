#pragma once
#include <kernel/pci.hpp>
#include <kernel/iommu_takeover.hpp>

namespace kernel::iommu {
class Engine;
struct Domain;
}

namespace kernel::device {
// Read-only state capture used to qualify the reviewed physical provider.
void survey_n100_controller(const pci::Function&, pci::Config);
}

namespace kernel::platform::azw_n100 {
bool matches_inventory(const pci::Inventory&);
bool prepare_handoff(iommu::TakeoverPlan&, pci::Config);
/** Completed board ownership and stopped Realtek MAC; no grant implied. */
bool retained_nic(size_t function, uint64_t bar, size_t bytes);
/** Open the sole retained NIC upstream port after protected DMA mapping. */
bool enable_nic_upstream(size_t function, iommu::Engine&, const iommu::Domain&);
/** Proof of completed whole-platform handoff and retained exact NVMe BAR. */
bool retained_nvme(size_t function, uint64_t bar, size_t bytes);
/** Reopen only the retained NVMe root port after its protected domain is installed. */
bool enable_nvme_upstream(size_t function, iommu::Engine&, const iommu::Domain&);
void report_handoff_obligations(const acpi::IoFirmware&);
}
