#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::memory {
constexpr uint64_t page_size = 4096;
constexpr uint64_t physical_limit = 1ull << 30; // Bootstrap window only.
constexpr uintptr_t kernel_base = 0xffffffff80000000ull;
constexpr uintptr_t direct_base = 0xffff800000000000ull;
constexpr uint64_t direct_capacity = 1ull << 46; // 64 TiB, four-level layout.
struct Range { uint64_t begin, end; };
struct ByteView { const uint8_t* data = nullptr; size_t size = 0; };
class BootInfo {
public:
    bool parse(const void* data, size_t available);
    size_t size() const { return size_; }
    size_t region_count() const;
    Range region(size_t index, uint32_t& type) const;
    bool overlaps_module(Range range) const;
    bool usable(Range range) const;
    uint64_t ram_end() const;
    ByteView acpi_rsdp() const;
    bool firmware(Range range) const;
private:
    const uint8_t* data_ = nullptr;
    const uint8_t* map_ = nullptr;
    size_t size_ = 0;
};

// SMP serialized; process/boot context. Physical frame ownership belongs to the caller.
// Zero denotes failure. Contiguous allocations accept a power-of-two alignment
// in pages, and optional physical bounds for DMA/bootstrap constraints.
class PageAllocator {
public:
    PageAllocator() = default;
    PageAllocator(const PageAllocator&) = delete;
    PageAllocator& operator=(const PageAllocator&) = delete;
    bool initialize(const BootInfo& boot, Range kernel, Range info);
    static size_t metadata_bytes(uint64_t limit);
    // Storage must be mapped, 8-byte aligned, disjoint from existing bitmaps,
    // and permanently owned by the caller. Existing allocations are preserved.
    bool expand(const BootInfo& boot, Range kernel, Range info,
                void* storage, size_t bytes, uint64_t limit);
    uint64_t allocate(size_t count = 1, size_t alignment = 1,
                      uint64_t minimum = 0, uint64_t maximum = UINT64_MAX);
    bool release(uint64_t address, size_t count = 1);
    size_t free_pages() const { return __atomic_load_n(&free_pages_, __ATOMIC_RELAXED); }
    uint64_t limit() const { return limit_; }
private:
    static constexpr size_t bootstrap_words = physical_limit / page_size / 64;
    uint64_t bootstrap_[bootstrap_words * 2]{};
    uint64_t* eligible_ = nullptr;
    uint64_t* used_ = nullptr;
    size_t words_ = 0, free_pages_ = 0, next_page_ = 0;
    uint64_t limit_ = 0;
    void populate(const BootInfo& boot, Range kernel, Range info);
};
extern PageAllocator pages;
const BootInfo& boot_information();
bool initialize(uintptr_t boot_info);
}
