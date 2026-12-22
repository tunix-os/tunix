// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci.hpp>

namespace kernel::usb::xhci {
/// Read the controller's firmware capability chain, acquiring register pages
/// before access. The caller has claimed configuration and the initial prefix.
bool claim_firmware_registers(size_t index, uint64_t base, size_t& bytes);

/// Caller owns the verified configuration and bootstrap register range.
/// Returns a refusal before mutation or halts if published hardware state is uncertain.
const char* retire_firmware_xhci(uint64_t address, uint64_t base, unsigned bytes,
                                 uint16_t requester, uint16_t msi, uint16_t msix, uint16_t pcie);
}
