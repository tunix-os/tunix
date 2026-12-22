// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci_allocation.hpp>
#include <kernel/pci_resources.hpp>

namespace kernel::pci {
struct AllocationIdentity {
    uint32_t identity;
    uint8_t header;
};
enum class AllocationState { untouched, published, configured };
// Caller pins complete configuration/bus/MMIO claims and proves provider-specific
// quiescence first. Only initially disabled, unassigned objects are admitted.
// First configuration write makes the transaction irreversible here: any error
// leaves published state and retained claims. Never restores unknown firmware.
bool program_allocation(ConfigWriter, const AllocationNode*, const AllocationIdentity*,
                        const AllocationPlan&, AllocationState&);
}
