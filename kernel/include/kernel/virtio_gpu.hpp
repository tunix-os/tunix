// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/virtio_pci.hpp>
#include <tunix/virtio_ring_layout.hpp>

namespace kernel::device::virtio::gpu {
constexpr uint64_t virgl = 1;
constexpr uint64_t edid = 1u << 1;
constexpr uint64_t blob = 1u << 3;

struct Control {
    unsigned depth{};
    uint32_t doorbell{}; ///< Byte offset within the validated notify capability.
    bool has_edid{}, has_virgl{}, has_blobs{};
};

/** Caller holds the device transition lock, has observed reset complete, and
 * owns the common registers. Refuse DMA without modern protected transport.
 * This initializes controlq only. The software text cursor needs no cursorq. */
template <class Registers>
bool prepare(Registers& r, const Layout& layout, unsigned budget_depth, Control& out,
             bool render_fixture = false) {
    if (!tunix::virtio::valid_depth(budget_depth) || budget_depth < 2 || r.read8(20))
        return false;
    r.write8(20, 1);
    r.write8(20, 3);
    r.write32(0, 0);
    uint64_t offered = r.read32(4);
    r.write32(0, 1);
    offered |= uint64_t(r.read32(4)) << 32;
    constexpr auto required = modern | platform;
    if ((offered & required) != required)
        return false;
    const auto rendering =
        render_fixture && (offered & virgl) ? virgl | (layout.host_bytes ? offered & blob : 0) : 0;
    const auto accepted = required | (offered & edid) | rendering;
    r.write32(8, 0);
    r.write32(12, uint32_t(accepted));
    r.write32(8, 1);
    r.write32(12, uint32_t(accepted >> 32));
    r.write8(20, 11);
    if (r.read8(20) != 11 || r.read16(18) < 2)
        return false;
    r.write16(22, 0);
    const unsigned maximum = r.read16(24);
    uint32_t doorbell;
    if (!tunix::virtio::valid_depth(maximum) || maximum < 2 || r.read16(28) ||
        !notify_offset(layout, r.read16(30), doorbell))
        return false;
    out = {maximum < budget_depth ? maximum : budget_depth, doorbell, bool(accepted & edid),
           bool(accepted & virgl), bool(accepted & blob)};
    return true;
}

/** Program only a provider-owned ring in a mapped DMA extent. Issuing
 * DRIVER_OK requires separate completion of IRQ and IOMMU admission.
 * A failed readback after a write requires acknowledged reset for reuse. */
template <class Registers>
bool bind(Registers& r, const Layout& layout, Control control, uint64_t iova, size_t extent,
          uint16_t vector) {
    const auto ring = tunix::virtio::RingLayout::for_depth(control.depth);
    if (!ring.bytes || control.depth < 2 || ring.bytes > extent || (iova & 15) ||
        iova > UINT64_MAX - extent || vector >= layout.vectors || r.read8(20) != 11)
        return false;
    r.write16(22, 0);
    uint32_t doorbell;
    if (r.read16(28) || r.read16(24) < control.depth ||
        !notify_offset(layout, r.read16(30), doorbell) || doorbell != control.doorbell)
        return false;
    r.write16(24, control.depth);
    r.write16(26, vector);
    r.write16(16, vector); // One routed vector wakes config and controlq work.
    if (r.read16(24) != control.depth || r.read16(26) != vector || r.read16(16) != vector)
        return false;
    const uint64_t addresses[]{iova, iova + ring.available, iova + ring.used};
    for (unsigned i = 0; i < 3; ++i) {
        r.write32(32 + i * 8, uint32_t(addresses[i]));
        r.write32(36 + i * 8, uint32_t(addresses[i] >> 32));
    }
    r.write16(28, 1);
    return r.read16(28) == 1;
}
}
