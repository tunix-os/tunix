// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/iommu.hpp>

namespace kernel::iommu {
bool initialize_laboratory_interrupts(Engine*, size_t, const TakeoverPlan&, Engine* const[2],
                                      const Scope*);
bool test_interrupts(Engine*, size_t, const TakeoverPlan&, Engine* const[2], const Scope*,
                     const acpi::IoFirmware&, const pci::Function* const[2],
                     memory::DeviceMapping*);
}
