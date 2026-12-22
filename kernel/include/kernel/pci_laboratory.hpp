// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci_resources.hpp>
#include <kernel/pci_acquisition.hpp>

namespace kernel::pci {
// Explicit emulator fixture profile only. Claims persist until shutdown; no device
// is exported to userspace. Unknown devices retain firmware/kernel ownership.
bool run_resource_laboratory(const Inventory&);
// Called only after explicit reviewed virtual-platform admission.
bool acquire_boot_resources(const Inventory&);
bool acquire_fixture_resources(ConfigWriter, const Inventory&, const acpi::Ecam&,
                               bool laboratory = true);
}
