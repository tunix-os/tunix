// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/memory.hpp>

namespace kernel::memory {
struct PhysicalAddress {
    uint64_t value;
};

struct VirtualAddress {
    uintptr_t value;
};
enum class Access { read_only, read_write }; // Dynamic mappings are always NX.
enum class Cache { write_back, uncached, write_combining };

struct Mapping {
    PhysicalAddress physical;
    size_t page_bytes;
    Access access;
    Cache cache;
    bool executable;
};

constexpr uintptr_t mapping_base = 0xffffc00000000000ull;
constexpr uintptr_t mapping_end = 0xffffd00000000000ull;
// The final PML4 branch is one VM lock domain for sparse device extents.
// Its last page is reserved for firmware copies.
constexpr uintptr_t device_mapping_base = mapping_end - (1ull << 39);
constexpr uintptr_t allocation_base = mapping_end;
// Sixteen independently locked PML4 branches: sparse 8-TiB managed VA.
constexpr size_t allocation_pages = 1ull << 31;
constexpr size_t allocation_arenas = 16; // Allocation sharding is independent of online CPU count.

/// Process/boot context on any CPU; no caller-held spinlocks/preemption guards.
/// IF is preserved but may be enabled while waiting for region locks or shootdowns.
/// Managed VA uses per-CPU-preferred arenas; extents may cross arena boundaries.
/// Public mutations are confined to the mapping window. They borrow physical
/// frames; the caller owns their lifetime. Kernel/direct-map mappings are fixed.
bool map_page(VirtualAddress va, PhysicalAddress pa, Access access,
              Cache cache = Cache::write_back);
bool unmap_page(VirtualAddress va);
bool protect_page(VirtualAddress va, Access access);
/// Exclusive fresh-frame owner only; no other writable aliases may exist.
/// Protection may split direct-map huge pages. Unprotect before allocator reuse.
bool protect_shadow_backing(PhysicalAddress pa, bool protect);
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
// Permanently published direct-map split tables; sample only at quiescent test boundaries.
uint64_t shadow_backing_table_pages();
#endif
bool query(VirtualAddress va, Mapping& result);
void* physical_pointer(PhysicalAddress pa); // Null for holes, MMIO, and guards.

/// Owns one contiguous virtual range backed by zeroed, possibly discontiguous
/// frames. The optional lower guard consumes VA but has no physical backing.
struct PageAllocation {
    void* base = nullptr;
    size_t count = 0; ///< Number of mapped pages.
    bool guarded = false;
};

struct ManagedUsage {
    uint64_t reserved_pages = 0, backing_pages = 0, metadata_pages = 0;
    /// Sum of per-arena high-water marks, not a simultaneous global peak or RSS.
    uint64_t arena_peak_pages = 0;
};

ManagedUsage managed_usage();
PageAllocation allocate_pages(size_t count, bool guard = false);
bool free_pages(PageAllocation allocation);

/// Seal only after initializing tokens, while the caller still has exclusive ownership.
bool seal_shadow_pages(PageAllocation allocation);

/// Release a retired shadow stack once no SSP or stale reference can reach it.
bool free_shadow_pages(PageAllocation allocation);

/// MMIO mappings require page alignment and never alias RAM with a new type.
/// The caller chooses a free address in the mapping window and owns unmapping.
bool map_mmio(VirtualAddress va, PhysicalAddress pa, size_t count);

/// Owns the virtual mapping and page tables. Device frames remain borrowed.
struct DeviceMapping {
    void* base = nullptr;
    size_t count = 0; ///< Number of mapped pages.
};

/// Map count pages from a page-aligned physical address in thread or boot context.
DeviceMapping map_device(PhysicalAddress pa, size_t count, Access access = Access::read_write);
/// Live firmware pages use the immutable boot memory cache policy. This grants
/// mapping ownership only; callers must separately own the firmware resource.
/// Never aliases allocator/loader/kernel memory. Released with unmap_device.
enum class FirmwareAccess { read_write, read_only, preserve_permissions };
/// read_write requires every page writable; preserve_permissions retains each
/// page's firmware protection. read_only may further restrict a writable page.
DeviceMapping map_firmware(PhysicalAddress pa, size_t count,
                           FirmwareAccess access = FirmwareAccess::read_write);
/// Return the exact mapping after the last client has stopped using its addresses.
bool unmap_device(DeviceMapping mapping);

/// Boot or ordinary thread context, no external locks. Serialized scratch
/// mappings retire through the normal VM domain/shootdown path. Copies at most
/// 4096 bytes per call and never exposes a writable firmware pointer.
/// Accepts mapped reserved/reclaim/NVS ranges above
/// legacy device memory; addresses must come from firmware, never probing.
/// Allocator-owned usable RAM and holes in the firmware map are rejected.
bool copy_firmware(const BootInfo& boot, PhysicalAddress pa, void* output, size_t bytes);
bool virtual_memory_self_test();
bool scaling_self_test();
uint64_t kernel_root(); // Immutable root; supervisor branches remain shared.
}
