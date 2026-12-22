// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/drivers/handoff.hpp>
#include <kernel/pci.hpp>

namespace kernel::device::rtl8169 {
/// RTL8168H firmware handoff covers these BARs before accessing the live MAC.
inline bool matches_mac(const pci::Function& f) {
    return f.vendor == 0x10ec && f.device_id == 0x8168 && f.class_revision == 0x02000015;
}

inline constexpr uint32_t bar_bytes[]{256, 0, 4096, 0, 16384, 0};

/** Trusted register transport. Widths are explicit: ChipCmd is an 8-bit register
 * adjacent to unrelated controls; widening its store is not permitted. The
 * caller owns all BAR/config/group resources and has withdrawn software access.
 */
struct Io {
    void* context;
    bool (*read)(void*, unsigned offset, unsigned width, uint32_t&);
    bool (*write)(void*, unsigned offset, unsigned width, uint32_t);
    uint64_t (*now)(void*); ///< Monotonic nanoseconds, independently qualified by the caller.
    void (*pause)(void*);   ///< Sleepable bounded wait; no admission/index lock is held.
};

/** Stop the reviewed XID 541 controller. Success is a controller-local proof,
 * not DMA retirement: PCI transaction drain, IRQ/IOMMU invalidations and backing
 * lifetime remain provider obligations. Failed attempted writes latch retention;
 * no reset is used to conceal a failed FIFO drain. Single-use result record.
 */
bool stop(Io, ControllerStop&);
/// Transport for an already claimed UC BAR2 page; does not own/unmap it.
Io mmio(volatile void*);
}
