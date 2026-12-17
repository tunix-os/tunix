#pragma once
#include <stddef.h>
#include <stdint.h>
#if __STDC_HOSTED__
#include <mutex>
#else
#include <kernel/spinlock.hpp>
#endif

namespace kernel::memory {
constexpr uint64_t page_size = 4096;
constexpr uint64_t physical_limit = 1ull << 30;     // Bootstrap window only.
constexpr uint64_t boot_address_limit = 1ull << 32; // Multiboot2 i386 handoff.
constexpr uintptr_t framebuffer_base = 0xffffe00000000000ull;
constexpr uintptr_t kernel_base = 0xffffffff80000000ull;
constexpr uintptr_t direct_base = 0xffff800000000000ull;
constexpr uint64_t direct_capacity = 1ull << 46; // 64 TiB, four-level layout.

// All memory ranges use a half-open [begin, end) interval. ByteView and
// BootInfo borrow their storage; parsing does not allocate or copy it.
struct Range {
    uint64_t begin, end;
};

struct ByteView {
    const uint8_t* data = nullptr;
    size_t size = 0;
};

struct Framebuffer {
    uint64_t address = 0, bytes = 0;
    uint32_t pitch = 0, width = 0, height = 0;
    uint8_t bpp = 0, type = 0;
    uint8_t red_position = 0, red_bits = 0, green_position = 0, green_bits = 0;
    uint8_t blue_position = 0, blue_bits = 0;
};

// Validated firmware memory policy, independent of virtual mapping ownership.
struct FirmwareMemory {
    bool write_back = false;
    bool writable = true;
    bool nvs = false;
};

class BootInfo {
public:
    bool parse(const void* data, size_t available);

    size_t size() const {
        return size_;
    }

    size_t region_count() const;
    Range region(size_t index, uint32_t& type) const;
    bool overlaps_module(Range range) const;
    bool module(size_t index, Range& range) const;
    bool usable(Range range) const;
    uint64_t ram_end() const;
    ByteView acpi_rsdp() const;
    /// Return a unique command-line value, borrowing validated boot memory.
    bool argument(const char* name, ByteView& value) const;
    /// Empty when GRUB supplied no root=. Reject ambiguous or truncated locators.
    bool root_source(char* output, size_t capacity) const;
    bool firmware(Range range) const;
    // Page-granular live firmware access. Rejects allocator RAM, modules,
    // framebuffer pages and ambiguous/unsupported EFI attributes.
    bool firmware_memory(Range range, FirmwareMemory& output) const;
    // Necessary memory-map evidence for preserved firmware DMA, not ownership
    // or proof of DRAM. Requires explicit reserved coverage in both boot maps;
    // unlike firmware_memory(), unlisted apertures and ACPI/runtime RAM refuse.
    // A trusted device provider must still prove the exact graphics backing,
    // exclude hardware apertures/kernel storage and retain its complete group.
    bool reserved_dma_memory(Range range) const;

    const Framebuffer& framebuffer() const {
        return framebuffer_;
    }

    bool efi() const {
        return efi_;
    }

    bool overlaps_framebuffer(Range range) const;
    uint64_t ap_page(Range kernel, Range info) const;

private:
    const uint8_t* data_ = nullptr;
    const uint8_t* map_ = nullptr;
    const uint8_t* efi_map_ = nullptr;
    size_t size_ = 0;
    Framebuffer framebuffer_{};
    bool efi_ = false;
};

// Sharded for SMP; process/boot context. Physical frame ownership belongs to the caller.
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
    bool expand(const BootInfo& boot, Range kernel, Range info, void* storage, size_t bytes,
                uint64_t limit);
    uint64_t allocate(size_t count = 1, size_t alignment = 1, uint64_t minimum = 0,
                      uint64_t maximum = UINT64_MAX);
    bool release(uint64_t address, size_t count = 1);
    /// Fairness quantum per physical shard visit. Callers can refill for longer ranges.
    static constexpr size_t batch_capacity = 32;
    // Scattered-frame refill/drain, batched by physical shard.
    // Release validates the whole batch before transferring ownership.
    size_t allocate_batch(uint64_t* frames, size_t capacity);
    bool release_batch(const uint64_t* frames, size_t count);
    // Excludes frames retained by the per-CPU frame caches.
    size_t free_pages() const;

    /// Boot-map usable RAM, including allocated frames; unchanged by allocation.
    size_t managed_pages() const {
        return managed_;
    }

    uint64_t limit() const {
        return limit_;
    }

private:
    static constexpr size_t bootstrap_words = physical_limit / page_size / 64;
    uint64_t bootstrap_[bootstrap_words * 2]{};

    // Eligibility is fixed after initialization/expansion; live ownership
    // changes under the shard locks. A zero used bit alone does not mean RAM.
    uint64_t* eligible_ = nullptr;
    uint64_t* used_ = nullptr;
    static constexpr size_t shard_count = 16, shard_words = 8;

    struct alignas(64) Shard {
#if __STDC_HOSTED__
        std::mutex lock;
#else
        SpinLock lock;
#endif
        size_t free = 0, cursor = 0;
    };

    Shard shards_[shard_count];
    class ShardGuard;

    static size_t shard_for(size_t word) {
        return (word / shard_words) % shard_count;
    }

    uint32_t release_mask(uint64_t address, size_t count) const;
    uint64_t take_single(size_t shard, uint64_t minimum, uint64_t maximum);
    size_t managed_ = 0;
    size_t words_ = 0;
    uint64_t limit_ = 0;
    uint64_t allocate_contiguous(size_t count, size_t alignment, uint64_t minimum,
                                 uint64_t maximum);
    bool release_unlocked(uint64_t address, size_t count);
    void populate(const BootInfo& boot, Range kernel, Range info);
};

extern PageAllocator pages;
const BootInfo& boot_information();
Range boot_storage();
bool initialize(uintptr_t boot_info);
}
