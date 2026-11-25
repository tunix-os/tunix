#pragma once
#include <kernel/device_admission.hpp>
#include <tunix/e1000_queue_layout.hpp>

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
    {tunix::e1000::arena_bytes, {tunix::e1000::iova, tunix::e1000::iova + tunix::e1000::arena_bytes}, 1, 1, device_read | device_write}};
// Modern virtio-net is a separate reviewed virtual provider. Only doorbells are
// writable by the driver: common configuration and MSI-X remain kernel-owned.
#ifndef TUNIX_NIC_QUEUE_PAIRS
#define TUNIX_NIC_QUEUE_PAIRS 1
#endif
inline constexpr unsigned virtio_pairs = TUNIX_NIC_QUEUE_PAIRS;
inline constexpr uint64_t virtio_pair_bytes = 73728;
inline constexpr uint64_t virtio_user_bytes = virtio_pairs * virtio_pair_bytes;
inline constexpr uint64_t virtio_dma_bytes = virtio_user_bytes + 4096;
inline constexpr RegisterRegion virtio_regions[]{{0x3000, 0x1000, 4, true}};
inline constexpr DevicePolicy virtio_policy{
    3, 0x1af4, 0x1041, 0x020000, 1, 1, virtio_regions, 1,
    "modern virtio-net notify page; kernel-owned features/reset/queue addresses/MSI-X",
    {virtio_dma_bytes, {0x1000, 0x1000 + virtio_dma_bytes}, 1, 1, device_read | device_write}};

inline bool reviewed(const pci::Function& function) {
    return matches(policy, function) || matches(virtio_policy, function);
}
}
