// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/iommu.hpp>
#include <kernel/block.hpp>

namespace kernel::ahci {
/**
 * Reviewed, isolated additional Q35 controllers. Firmware boot controller
 * stays blocked. All storage objects and hardware-visible backing are boot-owned.
 */
bool claim(size_t function, uint64_t registers, size_t register_bytes);
bool enroll(iommu::Engine*, size_t, const iommu::TakeoverPlan&, pci::Config);
bool start();
bool owns_engine(const iommu::Engine&);
bool fault(iommu::Engine&, uint16_t requester);
void contain(iommu::Engine* = nullptr); // Bounded MMIO, IRQ-safe, retains all DMA.
size_t disks();
bool geometry(unsigned disk, block::Geometry&);

/**
 * Runtime I/O goes through block_device.hpp, including its media admission gate.
 * The transport's submission/lifetime entrypoints are private to the driver.
 */

struct Statistics {
    uint64_t interrupts, submissions, retained_pages;
    uint32_t commands;
    bool failed, bus_master;
};

bool statistics(unsigned disk, Statistics&);
#if TUNIX_AHCI_TEST
void deny_staging(unsigned disk, bool deny);
bool inject_unmapped(unsigned disk, bool data);
#endif
void test();
}
