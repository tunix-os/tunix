// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/iommu.hpp>

namespace kernel::iommu {
// Boot-owned normal runtime; no device grants or laboratory transactions.
bool initialize_platform();
#if TUNIX_HARDWARE_SURVEY
/// Report the copied firmware and strict resolver's diagnostic decisions.
void survey_platform();
/// Sample live IVHD register banks before AML or device enrollment.
void survey_amd_units();
#endif
/// Read-only survey admission. Refusal leaves firmware interrupt and DMA state intact.
bool plan_amd_usb(TakeoverPlan&, pci::Config);
/// Retire all planned units and transfer eligible stopped controllers to the USB driver.
bool retire_amd_usb(TakeoverPlan&, pci::Config);
bool platform_dma_active();
bool platform_interrupts_active();

// Shared activation sequence. Caller has completed whole-unit handoff, runs
// in a BSP-pinned ordinary thread and retains all engines/plan until shutdown.
bool preflight_interrupt_routes(const TakeoverPlan&);
bool initialize_interrupts(Engine*, size_t, const TakeoverPlan&, bool runtime_paused = false);

}
