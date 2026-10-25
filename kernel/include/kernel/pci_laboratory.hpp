#pragma once
#include <kernel/pci_resources.hpp>
#include <kernel/pci_acquisition.hpp>

namespace kernel::pci {
// Explicit emulator fixture profile only. Claims persist until shutdown; no device
// is exported to userspace. Unknown devices retain firmware/kernel ownership.
bool run_resource_laboratory(const Inventory&);
bool claim_fixture_controller(const Inventory&, size_t index, uint64_t base, uint64_t bytes);
bool acquire_fixture_resources(ConfigWriter, const Inventory&, const acpi::Ecam&);
// Boot-owned immutable successful acquisition, including live resource tokens.
const DeviceAcquisition* fixture_acquisition(uint64_t epoch, uint64_t record);
}
