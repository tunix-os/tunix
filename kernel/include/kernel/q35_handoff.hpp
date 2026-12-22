// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/iommu.hpp>

namespace kernel::iommu {
// Explicit virtual Q35 provider, shared with the opt-in device laboratory.
struct Q35Handoff {
    pci::Config config;
    const pci::Inventory* inventory;
    const acpi::IoFirmware* io;
    const TakeoverPlan* plan;
    bool laboratory;
};

bool q35_target(const pci::Function&);
bool q35_supported(const pci::Inventory&, bool laboratory);
bool q35_handoff_platform(void*, const Scope&);
bool q35_handoff_function(void*, size_t, const pci::Function&, const Scope&);
}
