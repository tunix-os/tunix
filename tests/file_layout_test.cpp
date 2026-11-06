#include <kernel/file_layout.hpp>
#include <cassert>
#include <cstdio>
using kernel::file_pages::Layout;

int main() {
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
    std::puts("file layout: sparse, fragmented, overlapping and malformed extents passed");
}
