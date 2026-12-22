// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci.hpp>
#include <kernel/iommu_takeover.hpp>

namespace kernel::device::intel_gop {
struct Resources;
}

namespace kernel::iommu {
class Engine;
struct Domain;
}

namespace kernel::iommu::dmar {
bool matches_inventory(const pci::Inventory&);
/// Read-only DMAR admission; no SCI pause or controller mutation.
bool plan_handoff(iommu::TakeoverPlan&, pci::Config);
bool retire_handoff(iommu::TakeoverPlan&, pci::Config);
/// Fully retained device resources, scoped to the boot catalog index.
const device::intel_gop::Resources* retained_graphics(size_t function);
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
