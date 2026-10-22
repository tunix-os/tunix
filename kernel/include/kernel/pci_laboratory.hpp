#pragma once
#include <kernel/pci_resources.hpp>

namespace kernel::pci {
// Explicit Q35 emulator profile only. Claims persist until shutdown; no device
// is exported to userspace. Unknown devices retain firmware/kernel ownership.
bool prepare_q35_resources(const acpi::Ecam&);
bool acquire_q35_resources(ConfigWriter, const Inventory&, const acpi::Ecam&);
}
