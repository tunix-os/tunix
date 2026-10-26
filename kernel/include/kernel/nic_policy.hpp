#pragma once
#include <kernel/device_admission.hpp>

namespace kernel::device::nic {
// Intel 82574L rev 0 queue registers only. The kernel retains control/reset,
// NVM/flash, MDIO, filters, PCI configuration and interrupt programming. The
// exposed pages contain queue bases, lengths, heads/tails and queue controls;
// arbitrary descriptor DMA remains confined by the dedicated IOMMU arena.
inline constexpr RegisterRegion regions[]{{0x2000, 0x2000, 0, true}};
inline constexpr DevicePolicy policy{
    2,
    0x8086,
    0x10d3,
    0x020000,
    0,
    0,
    regions,
    1,
    "82574L RX/TX descriptor queues and doorbells; kernel-owned reset/NVM/IRQ controls",
    {32768, {0x1000, 0x9000}, 1, 1, device_read | device_write}};
}
