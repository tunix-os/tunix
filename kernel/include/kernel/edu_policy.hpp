// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_admission.hpp>

namespace kernel::device::edu {
// QEMU EDU revision 0x10: the complete first page exposes liveness, factorial,
// interrupt status/trigger/ack and DMA command registers. It authorizes arbitrary
// operations within that device model, including writes to its internal buffer;
// there is no command filtering. PCI MSI/BME and BAR configuration stay private.
// This profile matches a device, not a host chipset, and does not prove group
// isolation, firmware handoff, BAR extents or a usable DMA/IRQ remapper.
inline constexpr RegisterRegion regions[]{{0, 4096, 0, true}};
inline constexpr DevicePolicy policy{
    1,
    0x1234,
    0x11e8,
    0x00ff00,
    0x10,
    0x10,
    regions,
    1,
    "EDU computation, device-buffer DMA, interrupt generation and acknowledgment",
    {8192, {0x1000, 0x3000}, 1, 1, device_read | device_write},
    "edu"};
}
