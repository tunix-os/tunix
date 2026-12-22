// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Extent tree edits use the Linux ext4 extent format (fs/ext4/ext4_extents.h).
// No path, bitmap or parent pointer outlives the private prepared edit.
#include <kernel/ext2_mutation.hpp>
#include <kernel/ext_bitmap.hpp>

namespace kernel::ext2 {
using namespace htree;

namespace {
constexpr unsigned entry_size = 12;

uint8_t* entry(uint8_t* p, unsigned index) {
    return p + (index + 1) * entry_size;
}

unsigned length(const uint8_t* e) {
    const unsigned value = u16(e + 4);
    return value > ext4::initialized_limit ? value - ext4::initialized_limit : value;
}

void header(uint8_t* p, unsigned bytes, unsigned count, unsigned depth) {
    p16(p, ext4::extent_magic);
    p16(p + 2, count);
    p16(p + 4, bytes / entry_size - 1);
    p16(p + 6, depth);
    p32(p + 8, 0);
}

void branch(uint8_t* e, uint32_t key, uint64_t child) {
    p32(e, key);
    p32(e + 4, child);
    p16(e + 8, child >> 32);
    p16(e + 10, 0);
}

void run(uint8_t* e, uint32_t logical, uint64_t physical, unsigned count, bool unwritten) {
    p32(e, logical);
    p16(e + 4, count + (unwritten ? ext4::initialized_limit : 0));
    p16(e + 6, physical >> 32);
    p32(e + 8, physical);
}
}

struct Mutator::ExtentPath {
    struct Level {
        uint8_t* raw;
        unsigned slot;
        uint64_t block;
    } levels[ext4::max_depth + 1];

    unsigned depth;
};

long Mutator::extent_path(Inode& node, uint32_t logical, ExtentPath& path) {
    auto* raw = reinterpret_cast<uint8_t*>(node.blocks);
    path.depth = u16(raw + 6);
    uint64_t block = 0;
    uint32_t lower = 0;
    uint64_t upper = UINT32_MAX;
    for (unsigned i = 0;; ++i) {
        if (auto e = volume_.check_extent(node, raw, !i, path.depth - i, lower, upper))
            return e;
        const unsigned count = u16(raw + 2);
        unsigned slot = 0;
        while (slot + 1 < count && u32(entry(raw, slot + 1)) <= logical)
            ++slot;
        path.levels[i] = {raw, slot, block};
        if (i == path.depth)
            return 0;
        if (slot + 1 < count)
            upper = u32(entry(raw, slot + 1));
        lower = u32(entry(raw, slot));
        block = ext4::combine(u32(entry(raw, slot) + 4), u16(entry(raw, slot) + 8));
        for (unsigned n = 1; n <= i; ++n)
            if (path.levels[n].block == block)
                return -TU_EIO;
        if (auto e = volume_.allocated(block))
            return e;
        if (auto e = stage(block, raw))
            return e;
    }
}

// Like ext4_fallocate, create logical zeroes by reserving physical space
// without staging, caching or writing stale disk data. Walk holes by their
// validated end. A fragmented group may supply just a prefix of a request.
long Mutator::extent_reserve(Inode& node, uint64_t first, uint64_t end, unsigned window) {
    Volume::MappingScratch path;
    while (first < end) {
        uint64_t mapped;
        if (auto e = volume_.map(node, first, mapped, &path))
            return e;
        if (path.end <= first)
            return -TU_EIO;
        const auto stop = path.end < end ? path.end : end;
        if (mapped || path.unwritten_start) {
            if (!mapped)
                mapped = path.unwritten_start + first - path.first;
            // A reservation promises existing backing even for ranges
            // that read as holes. Verify their bitmaps before succeeding.
            for (; first < stop; ++first, ++mapped)
                if (auto e = volume_.allocated(mapped, &path))
                    return e;
            continue;
        }
        const auto group =
            node.allocation_group == UINT32_MAX ? inode_group(node.number) : node.allocation_group;
        unsigned count =
            stop - first < ext4::unwritten_limit ? unsigned(stop - first) : ext4::unwritten_limit;
        uint64_t physical;
        if (auto e = allocate_run(group, physical, count, false, &node, window, Fill::unwritten))
            return e;
        node.allocation_group = (physical - volume_.first_) / volume_.per_group_;
        if (auto e = extent_edit(node, first, physical, count, false, ExtentEdit::reserve))
            return e;
        first += count;
        path.first = path.end = 0;
    }
    return 0;
}

// Like ext4_punch_hole/ext4_zero_range, retain bytes outside the requested
// interval. Only the partial boundary blocks ever need payload I/O. Whole
// initialized blocks either become unwritten or return to their block group.
long Mutator::extent_clear(Inode& node, uint64_t offset, uint64_t end, bool punch,
                           unsigned window) {
    Volume::MappingScratch path;
    const auto size = volume_.block_bytes_;
    while (offset < end) {
        const auto first = offset / size;
        uint64_t physical;
        if (auto e = volume_.map(node, first, physical, &path))
            return e;
        if (path.end <= first)
            return -TU_EIO;
        const auto next = path.end * size < end ? path.end * size : end;
        if (!physical && !path.unwritten_start) {
            if (!punch) {
                if (auto e = extent_reserve(node, first, (next + size - 1) / size, window))
                    return e;
                path.first = path.end = 0;
            }
            offset = next;
            continue;
        }
        if (!punch && !physical) {
            // Existing unwritten extents already satisfy the zero range.
            const auto block = path.unwritten_start + first - path.first;
            for (auto i = first; i <= (next - 1) / size; ++i)
                if (auto e = volume_.allocated(block + i - first, &path))
                    return e;
            offset = next;
            continue;
        }
        if (offset % size || next - offset < size) {
            const auto within = offset % size;
            const auto amount = next - offset < size - within ? next - offset : size - within;
            if (physical && first * size < node.size) {
                uint8_t* data;
                if (auto e = stage(physical, data, true))
                    return e;
                work_->pages[staged(physical)].logical = first;
                __builtin_memset(data + within, 0, amount);
            }
            offset += amount;
            continue;
        }
        if (!physical)
            physical = path.unwritten_start + first - path.first;
        const auto bit = (physical - volume_.first_) % volume_.per_group_;
        const auto group_left = volume_.per_group_ - bit;
        const auto blocks = (next - offset) / size;
        const unsigned count = blocks < group_left ? blocks : group_left;
        if (!punch)
            for (unsigned i = 0; i < count; ++i)
                if (auto e = volume_.allocated(physical + i, &path))
                    return e;
        if (auto e = extent_edit(node, first, physical, count, false,
                                 punch ? ExtentEdit::punch : ExtentEdit::zero))
            return e;
        offset += uint64_t(count) * size;
        path.first = path.end = 0;
    }
    return 0;
}

long Mutator::extent_edit(Inode& node, uint32_t logical, uint64_t physical, unsigned count,
                          bool reserved, ExtentEdit edit) {
    const bool reservation = edit == ExtentEdit::reserve || edit == ExtentEdit::zero;
    const bool replace = edit == ExtentEdit::zero || edit == ExtentEdit::punch;
    const auto maximum = reservation ? ext4::unwritten_limit : ext4::initialized_limit;
    if (!count || count > maximum || count > UINT32_MAX - logical)
        return -TU_EFBIG;
    ExtentPath path;
    if (auto e = extent_path(node, logical, path))
        return e;
    const auto bytes = volume_.block_bytes_;
    const auto sectors = bytes / 512;
    const auto seed = volume_.checksums_.inode_seed(node.number, node.generation);
    auto seal = [&](uint8_t* data) {
        const auto tail = bytes / entry_size * entry_size;
        if (volume_.checksums_.enabled)
            p32(data + tail, ext4::crc(seed, data, tail));
    };
    auto allocate = [&](uint64_t& block, uint8_t*& data) -> long {
        if (node.sectors > volume_.sector_limit() - sectors)
            return -TU_EFBIG;
        // Place a new branch with its stream. Returning to the inode's
        // group for every split would serialize otherwise independent files.
        const auto group =
            node.allocation_group == UINT32_MAX ? inode_group(node.number) : node.allocation_group;
        if (auto e = allocate_block(group, block, reserved))
            return e;
        node.sectors += sectors;
        return stage(block, data, true);
    };

    // Inserting into an unwritten reservation splits it into up to three
    // records. Build only the changed leaf, merging initialized neighbours.
    auto* tmp = work_->extent_entries;
    auto* leaf = path.levels[path.depth].raw;
    const unsigned existing = u16(leaf + 2);
    // Sequential appends commonly extend the final extent in place. Preserve
    // the index keys and checksum only this leaf, without rebuilding siblings.
    if (!replace && existing) {
        auto* tail = entry(leaf, existing - 1);
        const unsigned blocks = length(tail);
        if ((u16(tail + 4) > ext4::initialized_limit) == reservation && blocks + count <= maximum &&
            u32(tail) + blocks == logical &&
            ext4::combine(u32(tail + 8), u16(tail + 6)) + blocks == physical) {
            if (node.sectors > volume_.sector_limit() - count * sectors)
                return -TU_EFBIG;
            node.sectors += count * sectors;
            p16(tail + 4, u16(tail + 4) + count);
            if (path.depth) {
                if (auto e = stage(path.levels[path.depth].block, leaf, true))
                    return e;
                seal(leaf);
            }
            return 0;
        }
    }
    unsigned n = 0;
    bool inserted = false, conversion = false;
    auto append = [&](uint32_t start, uint64_t block, unsigned amount, bool unwritten) {
        if (!amount)
            return;
        if (n) {
            auto* prev = tmp + (n - 1) * entry_size;
            const auto len = length(prev);
            const auto limit = unwritten ? ext4::unwritten_limit : ext4::initialized_limit;
            if ((u16(prev + 4) > ext4::initialized_limit) == unwritten && len + amount <= limit &&
                u32(prev) + len == start &&
                ext4::combine(u32(prev + 8), u16(prev + 6)) + len == block) {
                p16(prev + 4, u16(prev + 4) + amount);
                return;
            }
        }
        run(tmp + n++ * entry_size, start, block, amount, unwritten);
    };
    for (unsigned i = 0; i < existing; ++i) {
        const auto* e = entry(leaf, i);
        const auto start = u32(e), end = start + length(e);
        const auto block = ext4::combine(u32(e + 8), u16(e + 6));
        const bool unwritten = u16(e + 4) > ext4::initialized_limit;
        if (end > logical && start < logical + count) {
            if (edit == ExtentEdit::reserve || inserted || (!replace && !unwritten) ||
                logical < start || logical + count > end || physical != block + (logical - start))
                return -TU_EIO;
            append(start, block, logical - start, unwritten);
            if (edit != ExtentEdit::punch)
                append(logical, physical, count, reservation);
            append(logical + count, physical + count, end - logical - count, unwritten);
            inserted = conversion = true;
        } else {
            if (!inserted && logical < start) {
                append(logical, physical, count, reservation);
                inserted = true;
            }
            append(start, block, end - start, unwritten);
        }
    }
    if (replace && !conversion)
        return -TU_EIO;
    if (!inserted)
        append(logical, physical, count, reservation);
    if (edit == ExtentEdit::punch) {
        if (node.sectors < count * sectors)
            return -TU_EIO;
        if (auto e = free_run(physical, count))
            return e;
        node.sectors -= count * sectors;
    } else if (!conversion) {
        if (node.sectors > volume_.sector_limit() - count * sectors)
            return -TU_EFBIG;
        node.sectors += count * sectors;
    }

    // Propagate only a changed lower bound or a new right sibling. Root
    // promotion moves its short entry vector into one full external block.
    for (unsigned level = path.depth;; --level) {
        const auto& here = path.levels[level];
        auto* data = here.raw;
        const unsigned capacity = u16(data + 4);
        const auto depth = path.depth - level;
        if (!n) {
            // Empty interior leaves disappear with their incoming pointer.
            // Repeat upwards until a sibling survives or the root is empty.
            if (!level) {
                __builtin_memset(data, 0, sizeof(node.blocks));
                header(data, sizeof(node.blocks), 0, 0);
                return 0;
            }
            if (node.sectors < sectors)
                return -TU_EIO;
            if (auto e = free_run(here.block, 1))
                return e;
            work_->pages[staged(here.block)].dirty = false;
            node.sectors -= sectors;
            const auto& parent = path.levels[level - 1];
            const auto pos = parent.slot;
            n = u16(parent.raw + 2) - 1;
            __builtin_memcpy(tmp, entry(parent.raw, 0), pos * entry_size);
            if (pos < n)
                __builtin_memcpy(tmp + pos * entry_size, entry(parent.raw, pos + 1),
                                 (n - pos) * entry_size);
            continue;
        }
        const auto key = u32(tmp);
        if (!level) {
            const bool promote = n > capacity;
            if (promote) {
                if (depth == ext4::max_depth)
                    return -TU_EFBIG;
                uint64_t child;
                uint8_t* out;
                if (auto e = allocate(child, out))
                    return e;
                header(out, bytes, n, depth);
                __builtin_memcpy(entry(out, 0), tmp, n * entry_size);
                seal(out);
                branch(tmp, key, child);
                n = 1;
            }
            __builtin_memset(data, 0, sizeof(node.blocks));
            header(data, sizeof(node.blocks), n, depth + unsigned(promote));
            __builtin_memcpy(entry(data, 0), tmp, n * entry_size);
            return 0;
        }
        // Leave a full left sibling intact when the only change was a
        // right-edge append. Repeated 50/50 splits would waste half of
        // each old block and grow another index level prematurely.
        const bool append_only = n == capacity + 1 && u16(data + 2) == capacity &&
                                 ext4::same_record(entry(data, 0), tmp, capacity * entry_size);
        const unsigned left = append_only ? capacity : n > capacity ? n / 2 : n;
        const unsigned right = n - left;
        if (!append_only) {
            if (auto e = stage(here.block, data, true))
                return e;
            header(data, bytes, left, depth);
            __builtin_memcpy(entry(data, 0), tmp, left * entry_size);
            seal(data);
        }
        const auto& parent = path.levels[level - 1];
        const auto pos = parent.slot;
        if (!right && key == u32(entry(parent.raw, pos)))
            return 0;
        uint64_t sibling = 0;
        uint32_t split = 0;
        if (right) {
            uint8_t* out;
            if (auto e = allocate(sibling, out))
                return e;
            header(out, bytes, right, depth);
            __builtin_memcpy(entry(out, 0), tmp + left * entry_size, right * entry_size);
            split = u32(entry(out, 0));
            seal(out);
        }
        n = u16(parent.raw + 2);
        __builtin_memcpy(tmp, entry(parent.raw, 0), n * entry_size);
        p32(tmp + pos * entry_size, key);
        if (right) {
            auto* at = tmp + (pos + 1) * entry_size;
            __builtin_memmove(at + entry_size, at, (n - pos - 1) * entry_size);
            branch(at, split, sibling);
            ++n;
        }
    }
}

// A run never crosses a bitmap boundary. Touch each bitmap and pair of
// summary counters once, even when retiring a multi-gigabyte sequential file.
long Mutator::free_run(uint64_t first, unsigned count) {
    const auto base = volume_.first_;
    const auto per = volume_.per_group_;
    const auto bit = (first - base) % per;
    if (!count || first < base || first >= volume_.blocks_ || count > volume_.blocks_ - first ||
        count > per - bit)
        return -TU_EIO;
    // Validate an untouched group's bitmap and its live initialization flag
    // before freeing even the first slice of a multi-group extent.
    if (auto e = volume_.allocated(first))
        return e;
    const auto resize = volume_.resize_indirect_;
    const auto& zones = volume_.work_->zones;
    auto* next = zones.lower(first);
    if ((next != zones.end() && next->start < first + count) ||
        (resize >= first && resize - first < count))
        return -TU_EIO;
    const auto group = (first - base) / per;
    uint8_t* bits;
    if (auto e = stage(volume_.groups_[group].block_bitmap, bits, true))
        return e;
    if (bitmap::find(bits, bit, bit + count, false) != bit + count)
        return -TU_EIO;
    bitmap::fill(bits, bit, bit + count, false);
    if (work_->retired_count == MutationWorkspace::capacity)
        return -TU_E2BIG;
    work_->retired[work_->retired_count++] = {first, count};
    work_->retired_blocks += count;
    allocation_preferred_ = UINT32_MAX;
    volume_.work_->reservations[group].suggest(bit);
    return counts(group, int(count), 0);
}

long Mutator::extent_trim(Inode& node, uint64_t keep, bool& again, unsigned budget) {
    const auto bytes = volume_.block_bytes_, sectors = bytes / 512;
    const auto seed = volume_.checksums_.inode_seed(node.number, node.generation);
    for (;;) {
        // Leave enough staging for the next rightmost branch, its bitmap
        // and descriptor per level, and the final packed inode publication.
        constexpr auto reserve = 4 * (ext4::max_depth + 1) + 4;
        if (work_->retired_blocks >= budget ||
            work_->used + reserve > MutationWorkspace::capacity ||
            work_->retired_count + ext4::max_depth + 1 > MutationWorkspace::capacity) {
            again = true;
            return 0;
        }
        ExtentPath path;
        if (auto e = extent_path(node, UINT32_MAX, path))
            return e;
        // If the remaining single child fits in i_block, shorten the path
        // now. Repeat for a formerly deep tree, without reading unrelated leaves.
        auto* root = path.levels[0].raw;
        if (path.depth && u16(root + 2) == 1 && u16(path.levels[1].raw + 2) <= 4) {
            const auto& child = path.levels[1];
            if (node.sectors < sectors)
                return -TU_EIO;
            if (auto e = free_run(child.block, 1))
                return e;
            work_->pages[staged(child.block)].dirty = false;
            node.sectors -= sectors;
            const auto count = u16(child.raw + 2);
            __builtin_memset(root, 0, sizeof(node.blocks));
            header(root, sizeof(node.blocks), count, path.depth - 1);
            __builtin_memcpy(entry(root, 0), entry(child.raw, 0), count * entry_size);
            continue;
        }
        auto& leaf = path.levels[path.depth];
        if (!u16(leaf.raw + 2))
            return 0;
        auto* last = entry(leaf.raw, leaf.slot);
        const unsigned len = length(last);
        const auto end = uint64_t(u32(last)) + len;
        if (end <= keep)
            return 0;
        const auto physical = ext4::combine(u32(last + 8), u16(last + 6));
        const auto highest = physical + len - 1;
        const auto in_group = (highest - volume_.first_) % volume_.per_group_ + 1;
        unsigned release = len;
        if (release > end - keep)
            release = end - keep;
        if (release > in_group)
            release = in_group;
        if (release > budget - work_->retired_blocks)
            release = budget - work_->retired_blocks;
        if (node.sectors < release * sectors)
            return -TU_EIO;
        if (auto e = free_run(highest + 1 - release, release))
            return e;
        node.sectors -= release * sectors;
        if (release != len)
            p16(last + 4, u16(last + 4) - release);
        // Removing the rightmost entry cannot change a surviving lower key.
        // Empty nodes disappear bottom up; an empty tree always has depth 0.
        for (unsigned level = path.depth;; --level) {
            auto& here = path.levels[level];
            auto* data = here.raw;
            if (level != path.depth || release == len) {
                __builtin_memset(entry(data, here.slot), 0, entry_size);
                p16(data + 2, here.slot);
            }
            if (!level) {
                if (!u16(data + 2))
                    header(data, sizeof(node.blocks), 0, 0);
                break;
            }
            if (!u16(data + 2)) {
                if (node.sectors < sectors)
                    return -TU_EIO;
                if (auto e = free_run(here.block, 1))
                    return e;
                work_->pages[staged(here.block)].dirty = false;
                node.sectors -= sectors;
                continue;
            }
            if (auto e = stage(here.block, data, true))
                return e;
            const auto tail = bytes / entry_size * entry_size;
            if (volume_.checksums_.enabled)
                p32(data + tail, ext4::crc(seed, data, tail));
            break;
        }
    }
}
}
