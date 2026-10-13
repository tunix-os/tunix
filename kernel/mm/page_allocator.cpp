#include <kernel/memory.hpp>
#if !__STDC_HOSTED__
#include <kernel/memory_lock.hpp>
#endif

namespace kernel::memory {
PageAllocator pages;
namespace {
#if !__STDC_HOSTED__
SpinLock physical_lock;
#endif
bool overlaps(Range a, Range b) { return a.begin < b.end && b.begin < a.end; }
}
void PageAllocator::populate(const BootInfo& boot, Range kernel, Range info) {
    for (size_t i = 0; i < words_; ++i) { eligible_[i] = 0; used_[i] = 0; }
    free_pages_ = next_page_ = 0;
    for (size_t i = 0; i < boot.region_count(); ++i) {
        uint32_t type;
        auto range = boot.region(i, type);
        if (type != 1 || range.begin >= limit_) continue;
        if (range.end > limit_) range.end = limit_;
        for (auto page = (range.begin + page_size - 1) / page_size;
             page < range.end / page_size; ++page)
            eligible_[page / 64] |= 1ull << (page % 64);
    }
    for (size_t i = 0; i < boot.region_count(); ++i) {
        uint32_t type;
        auto range = boot.region(i, type);
        if (type == 1 || range.begin >= limit_ || range.begin == range.end) continue;
        if (range.end > limit_) range.end = limit_;
        for (auto page = range.begin / page_size;
             page < (range.end + page_size - 1) / page_size; ++page)
            eligible_[page / 64] &= ~(1ull << (page % 64));
    }
    for (size_t word = 0; word < words_; ++word) {
        auto bits = eligible_[word];
        while (bits) {
            const auto bit = __builtin_ctzll(bits);
            const uint64_t mask = 1ull << bit;
            bits &= ~mask;
            const uint64_t address = (word * 64 + bit) * page_size;
            const Range range{address, address + page_size};
            if (address < 0x100000 || overlaps(range, kernel) || overlaps(range, info) ||
                boot.overlaps_module(range)) eligible_[word] &= ~mask;
            else ++free_pages_;
        }
    }
}
bool PageAllocator::initialize(const BootInfo& boot, Range kernel, Range info) {
    eligible_ = bootstrap_;
    used_ = bootstrap_ + bootstrap_words;
    words_ = bootstrap_words;
    limit_ = physical_limit;
    populate(boot, kernel, info);
    return free_pages_ != 0;
}
size_t PageAllocator::metadata_bytes(uint64_t limit) {
    if (!limit || limit > direct_capacity) return 0;
    return ((limit / page_size + 63) / 64) * 2 * sizeof(uint64_t);
}
bool PageAllocator::expand(const BootInfo& boot, Range kernel, Range info,
                           void* storage, size_t bytes, uint64_t limit) {
    const auto required = metadata_bytes(limit);
    const auto start = reinterpret_cast<uintptr_t>(storage);
    if (!eligible_ || !storage || (start & 7) || !required || bytes < required ||
        limit < limit_ || (limit % page_size) || start > UINTPTR_MAX - required) return false;
    const Range target{start, start + required};
    if (overlaps(target, {reinterpret_cast<uintptr_t>(eligible_),
                          reinterpret_cast<uintptr_t>(eligible_) + words_ * sizeof(uint64_t)}) ||
        overlaps(target, {reinterpret_cast<uintptr_t>(used_),
                          reinterpret_cast<uintptr_t>(used_) + words_ * sizeof(uint64_t)})) return false;
    auto* old_used = used_;
    const auto old_words = words_;
    words_ = required / (2 * sizeof(uint64_t));
    eligible_ = static_cast<uint64_t*>(storage);
    used_ = eligible_ + words_;
    limit_ = limit;
    populate(boot, kernel, info);
    // Preserve table/metadata allocations made while only low RAM was usable.
    for (size_t i = 0; i < old_words; ++i) {
        used_[i] = old_used[i];
        auto bits = used_[i] & eligible_[i];
        while (bits) { bits &= bits - 1; __atomic_sub_fetch(&free_pages_, size_t(1), __ATOMIC_RELAXED); }
    }
    return true;
}
uint64_t PageAllocator::allocate(size_t count, size_t alignment, uint64_t minimum, uint64_t maximum) {
#if !__STDC_HOSTED__
    if (!allocation_context()) return 0;
    LockedIrq guard(physical_lock);
#endif
    if (!count || count > free_pages_ || !alignment || (alignment & (alignment - 1)) ||
        alignment > limit_ / page_size || minimum >= limit_) return 0;
    if (maximum > limit_) maximum = limit_;
    const size_t first = (minimum + page_size - 1) / page_size;
    const size_t end = maximum / page_size;
    if (first >= end || count > end - first) return 0;
    // Single-page fast path scans bitmap words and wraps once.
    if (count == 1 && alignment == 1 && minimum == 0 && maximum == limit_) {
        for (size_t n = 0; n < words_; ++n) {
            const auto word = (next_page_ / 64 + n) % words_;
            const auto available = eligible_[word] & ~used_[word];
            if (!available) continue;
            const auto bit = __builtin_ctzll(available);
            used_[word] |= 1ull << bit;
            __atomic_sub_fetch(&free_pages_, size_t(1), __ATOMIC_RELAXED);
            next_page_ = word * 64;
            return (word * 64 + bit) * page_size;
        }
        return 0;
    }
    for (size_t page = (first + alignment - 1) & ~(alignment - 1); page <= end - count;) {
        size_t offset = 0;
        for (; offset < count; ++offset) {
            const auto index = page + offset;
            const uint64_t mask = 1ull << (index % 64);
            if (!(eligible_[index / 64] & ~used_[index / 64] & mask)) break;
        }
        if (offset == count) {
            for (size_t i = page; i < page + count; ++i) used_[i / 64] |= 1ull << (i % 64);
            __atomic_sub_fetch(&free_pages_, count, __ATOMIC_RELAXED);
            return page * page_size;
        }
        page = (page + offset + alignment) & ~(alignment - 1);
    }
    return 0;
}
bool PageAllocator::release(uint64_t address, size_t count) {
#if !__STDC_HOSTED__
    if (!allocation_context()) return false;
    LockedIrq guard(physical_lock);
#endif
    if (!count || address % page_size || address >= limit_ || count > (limit_ - address) / page_size) return false;
    const size_t first = address / page_size;
    // Validate the entire run before changing any bits.
    for (size_t page = first; page < first + count; ++page)
        if (!(eligible_[page / 64] & used_[page / 64] & (1ull << (page % 64)))) return false;
    for (size_t page = first; page < first + count; ++page) used_[page / 64] &= ~(1ull << (page % 64));
    __atomic_add_fetch(&free_pages_, count, __ATOMIC_RELAXED);
    next_page_ = first;
    return true;
}
}
