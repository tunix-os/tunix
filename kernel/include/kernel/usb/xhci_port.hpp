// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/usb/xhci_protocol.hpp>

namespace kernel::usb::xhci {
enum class Speed { unknown, low, full, high, super };
Speed speed(const PortProtocol&, uint8_t id);
/// Negotiated signaling rate in kilobits/sec, zero when unavailable.
uint32_t speed_kbps(const PortProtocol&, uint8_t id, Speed);
// Owned USB 2 root port only. Does not allocate a device slot or publish DMA.
// Port writes preserve only RWS fields: never echo PED or unrelated W1C events.
bool reset_port(device::ControllerControl, const Capability&, unsigned port, uint32_t& status);
}
