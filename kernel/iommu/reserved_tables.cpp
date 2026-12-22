// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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
    if (count_ == pages_.size)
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
    if (!allocator.allocate || !ranges || !count || (levels != 3 && levels != 4))
        return false;
    // The handoff provider established requester ownership and selected these
    // exact firmware ranges. Count distinct table prefixes at each level so
    // disjoint ranges sharing a parent only fund that parent once.
    const auto limit = 1ull << (12 + 9 * levels);
    size_t tables = 1;
    for (size_t i = 0; i < count; ++i) {
        const auto& r = ranges[i];
        if (r.begin < 0x100000 || r.begin >= r.end || r.end > limit || (r.begin & 4095) ||
            (r.end & 4095) || (i && ranges[i - 1].end > r.begin))
            return false;
        for (unsigned level = 1; level < levels; ++level) {
            const unsigned shift = 12 + 9 * level;
            const auto first = r.begin >> shift, last = (r.end - 1) >> shift;
            const bool shared = i && ((ranges[i - 1].end - 1) >> shift) == first;
            tables += last - first + (shared ? 0 : 1);
        }
    }
    if (!pages_.allocate(tables))
        return false;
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
