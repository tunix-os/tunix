#pragma once
#include <kernel/iommu.hpp>

namespace kernel::iommu {
// Boot-owned normal runtime; no device grants or laboratory transactions.
bool initialize_platform();
#if TUNIX_HARDWARE_SURVEY
/// Report the copied firmware and strict resolver's diagnostic decisions.
void survey_platform();
/// Read the matched B650I chipset controls before AML or device enrollment.
void survey_f34_handoff();
/// Firmware-to-kernel ownership of the matched USB endpoint; never starts DMA.
void retire_f34_usb_firmware(pci::Config);
bool matches_f34_usb_firmware();
#endif
bool platform_dma_active();
bool platform_interrupts_active();

// Shared activation sequence. Caller has completed whole-unit handoff, runs
// in a BSP-pinned ordinary thread and retains all engines/plan until shutdown.
bool initialize_interrupts(Engine*, size_t, const TakeoverPlan&, bool runtime_paused = false);

}
