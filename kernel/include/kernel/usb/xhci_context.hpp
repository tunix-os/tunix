// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/usb/xhci_port.hpp>
#include <kernel/usb/configuration.hpp>
#include <stddef.h>
#include <stdint.h>

namespace kernel::usb::xhci {
struct DeviceRoute {
    uint32_t route = 0; // Five 4-bit downstream hub-port numbers, nearest first.
    uint8_t root_port = 0, speed_id = 0;
    uint8_t tt_slot = 0, tt_port = 0;
    bool multiple_tt = false;
    // Hub software identity retains actual port numbers even where the wire
    // route saturates ports 15..31 to the same four-bit value.
    uint32_t topology = 0;
};

// Construct a fresh Address Device input context. Output uses the controller's
// 32/64-byte context stride; reserved words remain zero. Buffer is CPU memory,
// not a hardware-owned output context. Publication and DMA registration belong
// to the adapter. No partially built context is submitted on failure.
bool address_context(void* buffer, size_t bytes, bool wide, DeviceRoute, uint64_t ep0_ring,
                     uint16_t max_packet);
// Add one USB 2 interrupt endpoint to a fresh Configure Endpoint input context.
// Caller supplies a stable output Slot Context snapshot after Address Device.
bool bulk_context(void*, size_t, bool, const void*, Speed, EndpointDescription, uint64_t ring);

/// USB 2 isochronous endpoint. The context keeps the active Slot fields
/// and changes only this interface's endpoint. A null ring drops it.
bool isochronous_context(void*, size_t, bool, const void*, Speed, EndpointDescription,
                         uint64_t ring);

bool interrupt_context(void* buffer, size_t bytes, bool wide, const void* slot_context, Speed,
                       EndpointDescription, uint64_t ring);
}
