#pragma once
#include <stdint.h>
#include <tunix/abi.h>

namespace kernel::file_pages {
/** Allocated disk slices of one logical 4-KiB regular-file page. Holes have no
 * extent. Offsets are partition-relative; bytes include the allocated EOF tail.
 * The geometry admission rule makes every extent independently sector writable. */
struct Layout {
    struct Extent {
        uint64_t disk = 0;   ///< Partition-relative byte address, not a media LBA.
        unsigned offset = 0; ///< Byte offset within the logical 4-KiB page.
        unsigned bytes = 0;  ///< Sector-aligned allocated length; gaps represent holes.
    } extents[8]{};

    unsigned count = 0; ///< Initialized extents, ordered by nonoverlapping logical offset.

    /** Clear only bytes that successful extent reads will not supply. Caller
     * has validated this layout and retains private, unpublished destination RAM.
     * Device errors must discard the entire page; EOF tails need a final clear
     * after I/O because allocated storage may extend beyond the file size. */
    void clear_holes(void* destination) const {
        auto* out = static_cast<uint8_t*>(destination);
        unsigned cursor = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto& e = extents[i];
            if (e.offset > cursor)
                __builtin_memset(out + cursor, 0, e.offset - cursor);
            cursor = e.offset + e.bytes;
        }
        if (cursor < 4096)
            __builtin_memset(out + cursor, 0, 4096 - cursor);
    }

    /// Keep each sector of other mapped to the same logical byte offset.
    /// Additions can fill holes without withdrawing a resident translation.
    bool preserves_storage(const Layout& other, unsigned prefix = 4096) const {
        return compare_storage(other, prefix, false);
    }

    /// Compare sector ownership, independent of how adjacent extents are merged.
    bool same_storage(const Layout& other) const { return compare_storage(other, 4096, true); }

private:
    bool compare_storage(const Layout& other, unsigned prefix, bool exact) const {
        if (!valid() || !other.valid())
            return false;
        for (unsigned offset = 0; offset < prefix; offset += 512) {
            uint64_t left = UINT64_MAX, right = UINT64_MAX;
            for (unsigned i = 0; i < count; ++i)
                if (offset >= extents[i].offset && offset - extents[i].offset < extents[i].bytes)
                    left = extents[i].disk + offset - extents[i].offset;
            for (unsigned i = 0; i < other.count; ++i)
                if (offset >= other.extents[i].offset &&
                    offset - other.extents[i].offset < other.extents[i].bytes)
                    right = other.extents[i].disk + offset - other.extents[i].offset;
            if (left != right && (exact || right != UINT64_MAX))
                return false;
        }
        return true;
    }

public:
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

/** Physical-page ownership assembled before index publication. A mask retains
 * 512-byte granularity for small filesystem blocks and unaligned partitions.
 * Logical sector offsets make redirected reads independent of extent grouping. */
struct Ownership {
    uint64_t page = 0;
    unsigned mask = 0;
    uint8_t offsets[8]{};
};

/// Build at most eight physical owners; failure publishes nothing to an index.
inline bool ownership(const Layout& layout, uint64_t base, Ownership (&owners)[8],
                      unsigned& count) {
    count = 0;
    if (base % 512 || !layout.valid())
        return false;
    for (unsigned e = 0; e < layout.count; ++e) {
        const auto& extent = layout.extents[e];
        if (base > UINT64_MAX - extent.disk - extent.bytes)
            return false;
        for (unsigned i = 0; i < extent.bytes; i += 512) {
            const auto absolute = base + extent.disk + i;
            unsigned slot = 0;
            while (slot < count && owners[slot].page != absolute / 4096)
                ++slot;
            if (slot == count)
                owners[count++] = {absolute / 4096, 0, {}};
            const unsigned sector = (absolute % 4096) / 512;
            owners[slot].mask |= 1u << sector;
            owners[slot].offsets[sector] = (extent.offset + i) / 512;
        }
    }
    return true;
}

/** Complete private replacement for one logical page. The filesystem resolves
 * storage and preserves untouched bytes before publication; VM owns residency.
 * EOF tails and holes must be initialized, never copied from uninitialized RAM. */
struct WritePage {
    uint64_t page = 0;
    unsigned valid = 4096; ///< Initialized prefix; remaining bytes are zero.
    Layout layout;
    uint8_t data[4096];
};

/** A contiguous logical byte range, including explicit holes. Disk offsets are
 * partition-relative. This is a mapping proof, not a lifetime pin or I/O request.
 * The backend admission lease must protect the mapping while it is consumed. */
struct Range {
    uint64_t offset = 0; ///< Logical file byte offset.
    uint64_t bytes = 0;  ///< Nonempty, sector-aligned length.
    uint64_t disk = 0;   ///< Partition-relative byte address; zero for holes.
    bool hole = false;   ///< No allocated storage; readers synthesize zeroes.

    bool valid() const {
        return bytes && !(offset % 512) && !(bytes % 512) && offset <= UINT64_MAX - bytes &&
               (hole ? disk == 0 : !(disk % 512) && disk <= UINT64_MAX - bytes);
    }
};

/** Inode-local bounded mapping reuse, serialized by the owning cache domain.
 * Invalidate before layout mutation (even failed preparation), storage reuse or
 * inode retirement. Content-only writes need not invalidate. No negative/error
 * result is retained. Epoch saturation disables retention instead of wrapping. */
class RangeCache {
public:
    using Map = long (*)(void*, uint64_t, uint64_t, Range&);

    void invalidate() {
        if (generation_ != UINT64_MAX)
            ++generation_;
        for (auto& entry : entries_)
            entry.epoch = 0;
    }

    uint64_t generation() const {
        return generation_;
    }

    long resolve(void* context, Map map, uint64_t offset, uint64_t maximum, Range& result) {
        if (!map || !maximum || offset % 512 || maximum % 512 || offset > UINT64_MAX - maximum)
            return -TU_EINVAL;
        for (const auto& entry : entries_)
            if (entry.epoch == generation_ && offset >= entry.range.offset &&
                offset - entry.range.offset < entry.range.bytes) {
                result = entry.range;
                const auto delta = offset - result.offset;
                result.offset = offset;
                result.bytes -= delta;
                if (!result.hole)
                    result.disk += delta;
                if (result.bytes > maximum)
                    result.bytes = maximum;
                return 0;
            }
        Range fresh;
        if (auto error = map(context, offset, maximum, fresh))
            return error;
        if (!fresh.valid() || fresh.offset != offset || fresh.bytes > maximum)
            return -TU_EIO;
        if (generation_ != UINT64_MAX)
            entries_[next_++ % 16] = {fresh, generation_};
        result = fresh;
        return 0;
    }

private:
    struct Entry {
        Range range;
        uint64_t epoch = 0;
    } entries_[16]{};

    uint64_t generation_ = 1;
    unsigned next_ = 0;
};

}
