// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_admission.hpp>
#include <tunix/hardware/rtl8169.hpp>

namespace kernel::device::nic {
/** Whole-controller authority for the reviewed RTL8168H revision. BAR2 exposes
 * reset/PHY, indirect own-device PCI/MSI-X and configuration/eFuse controls as
 * well as queues. The signed driver is trusted with those NIC-local effects;
 * this policy must never be described as a queue-only register grant.
 * All requester aliases must belong to the claimed isolation group. DMA and
 * interrupt remapping remain kernel-enforced outside the device. BAR4 and PCI
 * ECAM are not CPU-mapped to userspace. Retirement withdraws CPU access before
 * trusted reset/drain and mapping invalidation; uncertain state retains backing.
 * @see @ref md_docs_2rtl8169 "Hardware survey and authority review"
 */
inline constexpr RegisterRegion rtl8169_regions[]{{0, 4096, 2, true}};
inline constexpr DevicePolicy rtl8169_policy{
    4,
    0x10ec,
    0x8168,
    0x020000,
    0x15,
    0x15,
    rtl8169_regions,
    1,
    "RTL8168H whole register page including own-device indirect configuration; kernel IOMMU/IR ceiling",
    {tunix::rtl8169::arena_bytes,
     {tunix::rtl8169::iova, tunix::rtl8169::iova + tunix::rtl8169::arena_bytes},
     1,
     1,
     device_read | device_write},
    "rtl8169",
    "nic"};
// Declaration does not enable discovery or grant admission. A trusted physical
// provider must first qualify XID, acquisition, complete group and IRQ routing.
}
