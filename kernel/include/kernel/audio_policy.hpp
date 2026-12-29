// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_admission.hpp>
#include <tunix/hardware/hda.hpp>
#include <tunix/virtio_sound_layout.hpp>

namespace kernel::device::audio {
// Authority ceiling for the reviewed modern PCI transport. The capability
// parser must independently prove the notify-only page and MSI-X exclusion.
// Never expose feature, queue configuration or reset registers.
inline constexpr RegisterRegion notify[]{{0x3000, 4096, 4, true}};
inline constexpr auto maximum = tunix::virtio::sound::dma_ceiling();
inline constexpr DevicePolicy virtio_policy{
    7,
    0x1af4,
    0x1059,
    0x040100,
    1,
    1,
    notify,
    1,
    "VirtIO Sound queue doorbells; kernel-owned queue bases, reset and MSI-X",
    {maximum, {4096, 4096 + maximum}, 1, 1, device_read | device_write},
    "virtio-snd"};

// HDA has no writable doorbell. Its global registers share the page with
// read-only stream positions. Only the kernel programs list pointers, verbs,
// DMA engines and interrupts. The extra page holds every private BDL.
inline constexpr uint64_t hda_iova = 4096;
inline constexpr RegisterRegion hda_status[]{{0, 4096, 0, false}};

constexpr DevicePolicy hda_policy(uint64_t id, uint16_t pci_id) {
    constexpr auto bytes = tunix::hda::max_streams * tunix::hda::area + 4096;
    return {id,
            0x8086,
            pci_id,
            0x040300,
            0,
            255,
            hda_status,
            1,
            "HDA positions and PCM, kernel-owned cyclic DMA, codec verb filter, MSI",
            {bytes, {hda_iova, hda_iova + bytes}, 1, 1, device_read | device_write},
            "hda"};
}

inline constexpr DevicePolicy ich6 = hda_policy(8, 0x2668);
inline constexpr DevicePolicy ich9 = hda_policy(9, 0x293e);
} // namespace kernel::device::audio
