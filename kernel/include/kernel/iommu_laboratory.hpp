// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci.hpp>

namespace kernel::iommu {
// Explicit opt-in boot fixture, never a physical assignment entry point.
// Actual boot-owned engine state, not firmware-table presence.
bool laboratory_dma_active();
bool laboratory_interrupts_active();
bool test_q35(pci::Config, const pci::Inventory&, const acpi::IoFirmware&);
}
