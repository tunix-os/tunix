#include <kernel/iommu_reserved_tables.hpp>

namespace kernel::iommu {
TablePage* ReservedTables::find(uint64_t physical) {
    for (size_t i = 0; i < count_; ++i)
        if (pages_[i].physical == physical)
            return &pages_[i];
    return nullptr;
}

TablePage* ReservedTables::allocate(TableAllocator allocator, const ReservedMemory* ranges,
                                    size_t ranges_count, uint64_t limit) {
    if (count_ == capacity)
        return nullptr;
    TablePage page;
    if (!allocator.allocate(allocator.context, page))
        return nullptr;
    // Retain every transferred page, including a malformed allocator result.
    // Do not zero it until disjointness from device-visible memory is proven.
    auto* result = &pages_[count_++];
    *result = page;
    if (!page.physical || (page.physical & 4095) || page.physical >= limit || !page.words ||
        (reinterpret_cast<uintptr_t>(page.words) & 7))
        return nullptr;
    for (size_t i = 0; i + 1 < count_; ++i)
        if (pages_[i].physical == page.physical || pages_[i].words == page.words)
            return nullptr;
    for (size_t i = 0; i < ranges_count; ++i)
        if (page.physical < ranges[i].end && ranges[i].begin < page.physical + 4096)
            return nullptr;
    for (size_t i = 0; i < 512; ++i)
        page.words[i] = 0;
    return result;
}

bool ReservedTables::build(TableAllocator allocator, const ReservedMemory* ranges, size_t count,
                           unsigned levels) {
    if (attempted_)
        return false;
    attempted_ = true;
    if (!allocator.allocate || !ranges || !count || count > 8 || (levels != 3 && levels != 4))
        return false;
    // Initial physical provider needs only low stolen memory. Bound total
    // backing and fragmentation; do not round ranges out to large-page edges.
    uint64_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& r = ranges[i];
        if (r.begin < 0x100000 || r.begin >= r.end || r.end > (1ull << 32) || (r.begin & 4095) ||
            (r.end & 4095) || (i && ranges[i - 1].end > r.begin))
            return false;
        total += r.end - r.begin;
        if (total > (128ull << 20))
            return false;
    }
    const auto limit = 1ull << (12 + 9 * levels);
    auto* root = allocate(allocator, ranges, count, limit);
    if (!root)
        return false;
    for (size_t i = 0; i < count; ++i) {
        for (auto physical = ranges[i].begin; physical < ranges[i].end; physical += 4096) {
            auto* table = root;
            for (unsigned level = levels; level > 1; --level) {
                auto& entry = table->words[(physical >> (12 + 9 * (level - 1))) & 511];
                TablePage* child;
                if (!entry) {
                    child = allocate(allocator, ranges, count, limit);
                    if (!child)
                        return false;
                    entry = child->physical | 3; // Read/write, no superpage/bypass.
                } else {
                    child = find(entry & ~4095ull);
                    if (!child)
                        return false;
                }
                table = child;
            }
            auto& leaf = table->words[(physical >> 12) & 511];
            if (leaf)
                return false;
            leaf = physical | 3;
        }
    }
    complete_ = true;
    return true;
}
}
