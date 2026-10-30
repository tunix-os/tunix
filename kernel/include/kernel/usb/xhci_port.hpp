#pragma once
#include <kernel/usb/xhci_protocol.hpp>

namespace kernel::usb::xhci {
enum class Speed { unknown, low, full, high, super };
Speed speed(const PortProtocol&, uint8_t id);
// Owned USB 2 root port only. Does not allocate a device slot or publish DMA.
// Port writes preserve only RWS fields: never echo PED or unrelated W1C events.
bool reset_port(device::ControllerControl, const Capability&, unsigned port, uint32_t& status);
}
