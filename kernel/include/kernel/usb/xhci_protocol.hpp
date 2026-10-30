#pragma once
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
    PortProtocol ports[255]{};
};

// Read-only, bounded extended-capability chain walk. Duplicate port ownership,
// overlapping/truncated records and incomplete coverage refuse publication.
bool protocols(device::ControllerReader, const Capability&, Protocols&);
}
