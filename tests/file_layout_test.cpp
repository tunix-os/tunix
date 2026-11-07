#include <kernel/file_layout.hpp>
#include <cassert>
#include <cstdio>
using kernel::file_pages::Layout;

int main() {
    Layout merged, split;
    merged.count = 1;
    merged.extents[0] = {8192, 0, 4096};
    split.count = 4;
    for (unsigned i = 0; i < 4; ++i)
        split.extents[i] = {8192 + i * 1024, i * 1024, 1024};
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
