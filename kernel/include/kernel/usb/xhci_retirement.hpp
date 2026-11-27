#pragma once
#include <stdint.h>

namespace kernel::usb::xhci {
/// Survey only. Caller owns the verified ECAM and BAR and has drained AML.
/// Returns a refusal before mutation or halts if published hardware state is uncertain.
const char* retire_halted_xhci(uint64_t address, uint64_t base, unsigned bytes, uint16_t requester,
                               uint16_t msi, uint16_t msix, uint16_t pcie, bool boot_controller);
}
