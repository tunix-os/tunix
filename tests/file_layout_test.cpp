// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/file_layout.hpp>
#include <cassert>
#include <cstdio>
using kernel::file_pages::Layout;

int main() {
    Layout merged, split;
    assert(!(kernel::file_pages::LayoutView{nullptr, 1}).valid());
    assert(kernel::file_pages::LayoutView{}.valid());
    merged.count = 1;
    merged.extents[0] = {8192, 0, 4096};
    split.count = 4;
    for (unsigned i = 0; i < 4; ++i)
        split.extents[i] = {8192 + i * 1024, i * 1024, 1024};
    assert(merged.view().same_storage(merged.view()));
    assert(merged.same_storage(split) && split.same_storage(merged));
    split.extents[2].disk += 4096;
    assert(!merged.same_storage(split));
    Layout p;
    assert(p.valid()); // Entirely sparse page.
    p = {{{8192, 0, 1024}, {16384, 2048, 2048}}, 2};
    assert(p.valid());
    p.extents[1].disk = 8704;
    assert(!p.valid());
    p.extents[1].disk = 16384;
    p.extents[1].offset = 512;
    assert(!p.valid());
    p.extents[1].offset = 2048;
    p.extents[1].bytes = 4096;
    assert(!p.valid());
    p = {{{0, 0, 4096}}, 1};
    assert(p.valid());
    p.extents[0].disk = UINT64_MAX - 511;
    assert(!p.valid());
    p = {};
    p.count = 9;
    assert(!p.valid());
    p = {{{512, 0, 512}}, 1};
    assert(p.valid());
    p.extents[0].bytes = 1;
    assert(!p.valid());
    // Holes are initialized, while every allocated sector retains its poison
    // until a successful device read supplies it. Test all fragmented masks.
    for (unsigned mask = 0; mask < 256; ++mask) {
        Layout sparse;
        for (unsigned sector = 0; sector < 8; ++sector)
            if (mask & (1u << sector))
                sparse.extents[sparse.count++] = {uint64_t(sector * 8192), sector * 512, 512};
        unsigned char guarded[4098];
        for (auto& byte : guarded)
            byte = 0xa5;
        assert(sparse.valid());
        sparse.clear_holes(guarded + 1);
        assert(guarded[0] == 0xa5 && guarded[4097] == 0xa5);
        for (unsigned byte = 0; byte < 4096; ++byte)
            assert(guarded[byte + 1] == ((mask & (1u << (byte / 512))) ? 0xa5 : 0));
    }
    using kernel::file_pages::Ownership;
    using kernel::file_pages::ownership;
    Ownership owners[8];
    unsigned count;
    assert(ownership(merged, 0, owners, count) && count == 1);
    assert(owners[0].page == 2 && owners[0].mask == 255);
    for (unsigned i = 0; i < 8; ++i)
        assert(owners[0].offsets[i] == i);
    // A sector-aligned partition need not be aligned to a physical cache page.
    assert(ownership(merged, 512, owners, count) && count == 2);
    assert(owners[0].mask == 254 && owners[1].mask == 1 && owners[1].offsets[0] == 7);
    assert(!ownership(merged, 1, owners, count));
    assert(!ownership(merged, UINT64_MAX - 511, owners, count));
    Layout neighbor = {{{8192, 0, 1024}}, 1};
    assert(ownership(neighbor, 0, owners, count) && count == 1 && owners[0].mask == 3);
    auto first_mask = owners[0].mask;
    neighbor.extents[0].disk += 1024;
    assert(ownership(neighbor, 0, owners, count) && !(first_mask & owners[0].mask));
    neighbor.extents[0].disk -= 512;
    assert(ownership(neighbor, 0, owners, count) && (first_mask & owners[0].mask));
    // Every fragmented sector routes to its own logical offset, including holes.
    for (unsigned mask = 0; mask < 256; ++mask)
        for (unsigned shift = 0; shift < 8; ++shift) {
            Layout fragmented;
            for (unsigned i = 0; i < 8; ++i)
                if (mask & (1u << i))
                    fragmented.extents[fragmented.count++] = {uint64_t(i * 8192), i * 512, 512};
            assert(ownership(fragmented, shift * 512, owners, count));
            assert(count == fragmented.count);
            for (unsigned i = 0; i < count; ++i) {
                assert(owners[i].mask == (1u << shift));
                assert(owners[i].page == fragmented.extents[i].disk / 4096);
                assert(owners[i].offsets[shift] == fragmented.extents[i].offset / 512);
            }
        }
    using kernel::file_pages::Range;
    using kernel::file_pages::RangeCache;

    struct Backend {
        unsigned calls = 0;
        uint64_t disk = 65536;
        bool fail = false, malformed = false;
    } backend;

    auto map = [](void* p, uint64_t at, uint64_t size, Range& out) -> long {
        auto& b = *static_cast<Backend*>(p);
        ++b.calls;
        if (b.fail)
            return -TU_EIO;
        out = {at, b.malformed ? 0 : size, b.disk ? b.disk + at : 0, !b.disk};
        return 0;
    };
    RangeCache cache;
    Range result;
    assert(!cache.resolve(&backend, map, 0, 65536, result) && backend.calls == 1);
    for (unsigned i = 0; i < 16; ++i) {
        assert(!cache.resolve(&backend, map, i * 4096, 4096, result));
        assert(result.disk == backend.disk + i * 4096 && result.bytes == 4096);
    }
    assert(backend.calls == 1);
    // Inode mutation invalidates even a range covering the same logical bytes.
    auto epoch = cache.generation();
    cache.invalidate();
    backend.disk = 131072;
    assert(cache.generation() != epoch && !cache.resolve(&backend, map, 0, 4096, result));
    assert(result.disk == 131072 && backend.calls == 2);
    cache.invalidate();
    backend.fail = true;
    assert(cache.resolve(&backend, map, 0, 4096, result) == -TU_EIO);
    backend.fail = false;
    backend.disk = 0;
    assert(!cache.resolve(&backend, map, 0, 4096, result) && result.hole);
    cache.invalidate();
    backend.malformed = true;
    assert(cache.resolve(&backend, map, 0, 4096, result) == -TU_EIO);
    backend.malformed = false;
    assert(!cache.resolve(&backend, map, 0, 4096, result));
    assert(cache.resolve(&backend, map, 1, 4096, result) == -TU_EINVAL);
    assert(cache.resolve(&backend, map, 0, 0, result) == -TU_EINVAL);
    assert(cache.resolve(&backend, map, UINT64_MAX - 511, 1024, result) == -TU_EINVAL);
    std::puts("file layout: sparse, fragmented, overlapping and malformed extents passed");
}
