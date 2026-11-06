#pragma once
#include <stdint.h>

namespace kernel::file_pages {
/** Allocated disk slices of one logical 4-KiB regular-file page. Holes have no
 * extent. Offsets are partition-relative; bytes include the allocated EOF tail.
 * The geometry admission rule makes every extent independently sector writable. */
struct Layout {
    struct Extent {
        uint64_t disk = 0;
        unsigned offset = 0, bytes = 0;
    } extents[8]{};

    unsigned count = 0;

    /// Reject overlapping logical slices, duplicate physical blocks and overflow
    /// before publishing any ownership mask. Holes and fragmented extents are valid.
    bool valid() const {
        if (count > 8)
            return false;
        unsigned end = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto& e = extents[i];
            if (!e.bytes || e.offset < end || e.offset >= 4096 || e.bytes > 4096 - e.offset ||
                e.disk % 512 || e.offset % 512 || e.bytes % 512 || e.disk > UINT64_MAX - e.bytes)
                return false;
            end = e.offset + e.bytes;
            for (unsigned j = 0; j < i; ++j)
                if (e.disk < extents[j].disk + extents[j].bytes &&
                    extents[j].disk < e.disk + e.bytes)
                    return false;
        }
        return true;
    }
};
}
