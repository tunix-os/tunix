// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/iommu_reserved_tables.hpp>
#include <cassert>
#include <cstdio>
#include <memory>
#include <vector>
using namespace kernel::iommu;

struct Pool {
    std::vector<std::unique_ptr<uint64_t[]>> storage;
    unsigned fail = 0;
    uint64_t base = 0x100000;

    static bool allocate(void* context, TablePage& page) {
        auto& p = *static_cast<Pool*>(context);
        if (p.fail && p.storage.size() + 1 == p.fail)
            return false;
        auto words = std::make_unique<uint64_t[]>(512);
        for (size_t i = 0; i < 512; ++i)
            words[i] = UINT64_MAX;
        page = {p.base + p.storage.size() * 4096, words.get()};
        p.storage.push_back(std::move(words));
        return true;
    }

    uint64_t translate(uint64_t root, uint64_t address, unsigned levels) const {
        auto table = root;
        for (unsigned level = levels; level; --level) {
            assert(table >= base && (table - base) / 4096 < storage.size());
            const auto entry =
                storage[(table - base) / 4096][(address >> (12 + 9 * (level - 1))) & 511];
            if (!(entry & 3))
                return 0;
            assert((entry & 4095) == 3);
            table = entry & ~4095ull;
        }
        return table;
    }
};

int main() {
    const ReservedMemory range{0x7c000000, 0x80800000};
    for (unsigned levels : {3u, 4u}) {
        Pool pool;
        ReservedTables tables;
        assert(tables.build({&pool, Pool::allocate}, &range, 1, levels));
        for (uint64_t a = range.begin; a < range.end; a += 4096)
            assert(pool.translate(tables.root(), a, levels) == a);
        for (uint64_t a : {0ull, 0x7bfff000ull, 0x80800000ull, 0xfffff000ull})
            assert(!pool.translate(tables.root(), a, levels));
        const auto allocations = tables.count();
        assert(!tables.build({&pool, Pool::allocate}, &range, 1, levels));
        for (unsigned n = 1; n <= allocations; ++n) {
            Pool failing;
            failing.fail = n;
            ReservedTables partial;
            assert(!partial.build({&failing, Pool::allocate}, &range, 1, levels));
            assert(!partial.root() && partial.count() == n - 1);
        }
    }
    Pool pool;
    ReservedTables malformed;
    ReservedMemory overlap[]{{0x70000000, 0x70002000}, {0x70001000, 0x70003000}};
    assert(!malformed.build({&pool, Pool::allocate}, overlap, 2, 4) && pool.storage.empty());
    Pool spread;
    ReservedTables scattered;
    ReservedMemory sparse[90]{};
    for (size_t i = 0; i < 90; ++i) {
        sparse[i].begin = (1ull << 32) + (i << 22);
        sparse[i].end = sparse[i].begin + (2ull << 20);
    }
    assert(scattered.build({&spread, Pool::allocate}, sparse, 90, 3));
    assert(scattered.count() > 80);
    for (const auto& r : sparse) {
        assert(spread.translate(scattered.root(), r.end - 4096, 3) == r.end - 4096);
        assert(!spread.translate(scattered.root(), r.end, 3));
    }
    Pool collision;
    collision.base = range.begin;
    ReservedTables rejected;
    assert(!rejected.build({&collision, Pool::allocate}, &range, 1, 4));
    assert(rejected.count() == 1 && collision.storage[0][0] == UINT64_MAX);
    puts(
        "PASS: exact reserved identity mappings across 1-GiB boundary, unmapped neighbors and allocation failure retention");
}
