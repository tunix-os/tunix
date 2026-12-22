// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/owned_array.hpp>
#include <kernel/usb/xhci_capability.hpp>

namespace kernel::usb::xhci {
// Port numbers in the controller ABI are one-based; this array is zero-based.
// Preserve protocol speed descriptors rather than interpreting a device's speed
// ID as a universal USB speed. USB 2's default IDs apply only without PSI data.
struct PortProtocol {
    uint8_t major = 0, minor = 0, slot_type = 0, speed_count = 0;
    uint32_t speeds[15]{};
};

struct Protocols {
    OwnedArray<PortProtocol> ports; // One entry per advertised root port.
};

// Read-only, bounded extended-capability chain walk. Duplicate port ownership,
// overlapping/truncated records refuse publication. Unassigned ports stay unavailable.
bool protocols(device::ControllerReader, const Capability&, Protocols&);
}
