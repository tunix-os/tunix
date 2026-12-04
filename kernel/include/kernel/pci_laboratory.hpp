#pragma once
#include <kernel/pci_resources.hpp>
#include <kernel/pci_acquisition.hpp>

namespace kernel::pci {
// Explicit emulator fixture profile only. Claims persist until shutdown; no device
// is exported to userspace. Unknown devices retain firmware/kernel ownership.
bool run_resource_laboratory(const Inventory&);
// Called only after explicit reviewed virtual-platform admission.
/// Explicit native-display boot selection on a reviewed virtual GPU.
bool gpu_handoff_requested(const Function&);
bool acquire_boot_resources(const Inventory&);
bool acquire_fixture_resources(ConfigWriter, const Inventory&, const acpi::Ecam&,
                               bool laboratory = true);
// Boot-owned immutable successful acquisition, including live resource tokens.
const DeviceAcquisition* fixture_acquisition(uint64_t epoch, uint64_t record);
}
