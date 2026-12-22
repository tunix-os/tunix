// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/cpu_bitmap.hpp>
#include <kernel/iommu.hpp>
#include <kernel/block_device.hpp>

namespace kernel::nvme {
/**
 * Boot-owned controller lifecycle. Call only through reviewed platform handoff.
 * No userspace capability or class-wide physical admission is implied.
 * @see [NVMe ownership, queues and containment](nvme.md)
 */
bool claim(size_t function, uint64_t bar, size_t bytes);
/** VT-d firmware-retained controller. Writes require separate partition admission. */
bool retain_readonly(size_t function, uint64_t bar, size_t bytes);
/** Attach blocked domains before interrupt remapping is initialized. */
bool enroll(iommu::Engine*, size_t, const iommu::TakeoverPlan&, pci::Config);
/** Sleepable bootstrap after remapping; publishes immutable devices on success. */
bool start();
void test();
void read_test();
void persistence_boot();
#if TUNIX_NVME_PERSIST_TEST
/** Bootstrap-only, after GPT and filesystem identity checks; grants no device ownership. */
bool allow_partition_writes(const block::Device&, uint64_t first, uint64_t sectors);
#endif
uint64_t interrupt_count();
/// Diagnostic evidence: actual IRQ CPUs, not merely programmed destination bits.
bool interrupt_placement(x86::CpuBitmap& observed, x86::CpuBitmap& configured);
#if TUNIX_NVME_TEST
bool inject_dma_fault(bool command = false);
void inject_bad_completion();
bool contained();
void deny_staging(bool);
#endif
/** Fault attribution only; does not grant ownership or activate a requester. */
bool owns_engine(const iommu::Engine&);
bool fault(iommu::Engine&, uint16_t requester);
/** Close admission and mask mastering, retaining every uncertain allocation. */
void contain(iommu::Engine* = nullptr);
}
