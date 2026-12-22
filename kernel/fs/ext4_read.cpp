// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Native ext4 disk-format support. See Linux v6.12 fs/ext4/{super,extents,orphan}.c
// for the feature checks, extent length encoding and checksum domains.
#include <kernel/ext2.hpp>
#include <tunix/mount_options.hpp>

namespace kernel::ext2 {
using htree::u16;
using htree::u32;

long Volume::open_ext4(const uint8_t* s) {
    using namespace ext4;
    if (!(incompat_ & extents) ||
        (compat_ &
         ~(0x38u | journal | sparse_super2 | ext4::fast_commit | stable_inodes | orphan_file)) ||
        (incompat_ &
         ~(2u | meta_bg | large_dir | extents | wide | flex_bg | csum_seed | recover)) ||
        (readonly_ &
         ~(3u | huge_file | gdt_csum | dir_nlink | extra_isize | metadata_csum | orphan_present)))
        return -TU_ENOTSUP;
    first_inode_ = u32(s + 84);
    if (first_inode_ < 11 || first_inode_ > inodes_)
        return -TU_EIO;
    if ((incompat_ & meta_bg) && (compat_ & 0x10)) // resize_inode and meta_bg are exclusive.
        return -TU_EIO;
    if ((readonly_ & orphan_present) && !(compat_ & orphan_file))
        return -TU_EIO;
    checksums_.enabled = readonly_ & metadata_csum;
    if (checksums_.enabled) {
        if (s[373] != 1)
            return -TU_ENOTSUP;
        if (crc(~0u, s, 1020) != u32(s + 1020))
            return -TU_EIO;
    } else if (incompat_ & csum_seed)
        return -TU_ENOTSUP;
    __builtin_memcpy(uuid_, s + 104, 16);
    if ((readonly_ & gdt_csum) && !checksums_.enabled)
        checksums_.enable_legacy(uuid_);
    if (compat_ & sparse_super2) {
        backups_[0] = u32(s + 588);
        backups_[1] = u32(s + 592);
    }
    checksums_.seed = incompat_ & csum_seed ? u32(s + 624) : crc(~0u, uuid_, 16);
    if (incompat_ & wide) {
        // Physical extent addresses have 48 bits even on 64bit volumes.
        blocks_ = combine(u32(s + 4), u32(s + 336));
        if (u16(s + 254) != 64 || blocks_ > (uint64_t(1) << 48))
            return -TU_ENOTSUP;
        if (combine(u32(s + 8), u32(s + 340)) > blocks_ ||
            combine(u32(s + 12), u32(s + 344)) > blocks_)
            return -TU_EIO;
        checksums_.descriptor_bytes = 64;
    }
    if (readonly_ & extra_isize) {
        extra_bytes_ = u16(s + 350);
        if (inode_bytes_ < 128 || extra_bytes_ > inode_bytes_ - 128 ||
            extra_bytes_ < u16(s + 348) || (extra_bytes_ & 3))
            return -TU_EIO;
    }
    if ((incompat_ & recover) && !(compat_ & journal))
        return -TU_EIO;
    if (compat_ & journal) {
        // The binary defaults precede s_mount_opts, just as in ext4_fill_super.
        // The latter is a bounded field, possibly without a final NUL.
        // An image can suggest journaling policy but cannot change nosuid,
        // read-only, device access or namespace policy via this string.
        const auto data = u32(s + 256) & 0x0060; // EXT4_DEFM_JMODE
        journal_defaults_ = data == 0x0020   ? TU_MOUNT_DATA_JOURNAL
                            : data == 0x0060 ? TU_MOUNT_DATA_WRITEBACK
                                             : TU_MOUNT_DATA_ORDERED;
        char text[64 + 1]{};
        __builtin_memcpy(text, s + 512, sizeof(text) - 1);
        for (auto* option = text; *option;) {
            auto* next = option;
            while (*next && *next != ',')
                ++next;
            if (*next)
                *next++ = 0;
            unsigned set, clear;
            if (tunix::fstab::journal_option(option, set, clear))
                journal_defaults_ = (journal_defaults_ | set) & ~clear;
            option = next;
        }
        journal_inode_ = u32(s + 224);
        // A journal added to an existing filesystem may have been allocated
        // a normal inode number. Its identity comes from s_journal_inum.
        if (!journal_inode_ || u32(s + 228))
            return -TU_ENOTSUP; // An external journal requires another media lease.
        if (journal_inode_ != 8 && (journal_inode_ < first_inode_ || journal_inode_ > inodes_))
            return -TU_EIO;
    } else if (compat_ & ext4::fast_commit)
        return -TU_EIO;
    if (compat_ & orphan_file) {
        const auto number = u32(s + 640);
        if (!ordinary_inode(number))
            return -TU_EIO;
        orphan_inode_ = number;
    }
    return 0;
}

// The inode has room for four entries. In an external block the remainder
// after the last slot contains the metadata checksum, even in a sparse tree.
long Volume::check_extent(const Inode& node, const uint8_t* p, bool root, unsigned depth,
                          uint32_t lower, uint64_t upper, bool verify) const {
    const unsigned count = u16(p + 2), capacity = u16(p + 4);
    if (u16(p) != ext4::extent_magic || u16(p + 6) != depth || depth > ext4::max_depth ||
        capacity != (root ? 4 : (block_bytes_ - 12) / 12) || count > capacity ||
        (!count && (!root || depth)))
        return -TU_EIO;
    if (!root && checksums_.enabled && verify) {
        const auto length = (capacity + 1) * 12;
        if (ext4::crc(checksums_.inode_seed(node.number, node.generation), p, length) !=
            u32(p + length))
            return -TU_EIO;
    }
    uint64_t next = lower;
    for (unsigned i = 0; i < count; ++i) {
        const auto* entry = p + 12 + i * 12;
        const uint64_t start = u32(entry);
        if (start < next || start >= upper || (!root && !i && start != lower))
            return -TU_EIO;
        if (depth) {
            const auto child = ext4::combine(u32(entry + 4), u16(entry + 8));
            if (!child || child >= blocks_)
                return -TU_EIO;
            next = start + 1;
        } else {
            const unsigned raw = u16(entry + 4);
            const auto length = raw > ext4::initialized_limit ? raw - ext4::initialized_limit : raw;
            const auto physical = ext4::combine(u32(entry + 8), u16(entry + 6));
            next = start + length;
            if (!length || next > upper || !physical || physical + length > blocks_)
                return -TU_EIO;
        }
    }
    return 0;
}

long Volume::extent_map(const Inode& node, uint64_t logical, uint64_t& physical,
                        MappingScratch* scratch, bool system) const {
    if (logical >= UINT32_MAX)
        return -TU_EFBIG;
    if (scratch && scratch->first <= logical && logical < scratch->end) {
        physical = scratch->extent_start ? scratch->extent_start + logical - scratch->first : 0;
        return physical ? allocated(physical, scratch) : 0;
    }

    if (scratch)
        scratch->unwritten_start = 0;
    auto* p = reinterpret_cast<const uint8_t*>(node.blocks);
    const unsigned depth = u16(p + 6);
    uint8_t storage[4096];
    uint32_t lower = 0;
    uint64_t ancestors[ext4::max_depth];
    uint64_t upper = UINT32_MAX;
    for (unsigned level = 0;; ++level) {
        if (auto error = check_extent(node, p, !level, depth - level, lower, upper))
            return error;
        unsigned first = 0, last = u16(p + 2);
        while (first < last) {
            const unsigned mid = (first + last) / 2;
            if (u32(p + 12 + mid * 12) <= logical)
                first = mid + 1;
            else
                last = mid;
        }
        if (first < u16(p + 2))
            upper = u32(p + 12 + first * 12);
        if (!first) {
            physical = 0;
            if (scratch) {
                scratch->first = logical;
                scratch->end = upper;
                scratch->extent_start = 0;
            }
            return 0;
        }
        const auto* e = p + first * 12;
        lower = u32(e);
        if (level == depth) {
            const unsigned raw = u16(e + 4);
            const auto length = raw > ext4::initialized_limit ? raw - ext4::initialized_limit : raw;
            const bool covered = logical - lower < length;
            const auto start = ext4::combine(u32(e + 8), u16(e + 6));
            for (unsigned i = 0; i < level; ++i)
                if (ancestors[i] >= start && ancestors[i] - start < length)
                    return -TU_EIO;
            // Unwritten reservations read as zero even if the underlying
            // sectors still contain bytes from a previous allocation.
            physical = covered && raw <= ext4::initialized_limit ? start + logical - lower : 0;
            if (scratch) {
                scratch->first = covered ? lower : logical;
                scratch->end = covered ? uint64_t(lower) + length : upper;
                scratch->extent_start = physical ? start : 0;
                scratch->unwritten_start = covered && raw > ext4::initialized_limit ? start : 0;
            }
            return physical ? allocated(physical, scratch) : 0;
        }
        const auto child = ext4::combine(u32(e + 4), u16(e + 8));
        for (unsigned i = 0; i < level; ++i)
            if (child == ancestors[i])
                return -TU_EIO;
        ancestors[level] = child;
        if (auto error = allocated(child, scratch))
            return error;
        // Each system-file branch is entered at its exact lower bound once.
        if (system && logical == lower &&
            !work_->zones.add({child, 1, node.number, ext4::Kind::reserved}))
            return -TU_ENOMEM;
        if (auto error = bytes(uint64_t(child) * block_bytes_, storage, block_bytes_))
            return error;
        p = storage;
    }
}

long Volume::system_file(uint32_t number, bool journal) {
    Inode node;
    if (auto e = load_inode(number, node, true))
        return e;
    if ((node.mode & TU_S_IFMT) != TU_S_IFREG || !(node.flags & ext4::extent_inode) || !node.size ||
        node.size % block_bytes_ || node.xattr || node.links != 1)
        return -TU_EIO;
    const auto count = node.size / block_bytes_;
    if (count > blocks_ || count > UINT32_MAX)
        return -TU_EIO;
    auto& slots = work_->orphans;
    if (!journal &&
        !slots.prepare(count, block_bytes_, checksums_.inode_seed(number, node.generation)))
        return -TU_ENOMEM;
    MappingScratch scratch;
    for (uint32_t logical = 0; logical < count;) {
        uint64_t physical;
        if (auto e = extent_map(node, logical, physical, &scratch, true))
            return e;
        if (!physical || scratch.end > count)
            return -TU_EIO;
        const uint32_t length = scratch.end - logical;
        for (unsigned n = 1; n < length; ++n)
            if (auto e = allocated(physical + n, &scratch))
                return e;
        if (!work_->zones.add({physical, length, logical,
                               journal ? ext4::Kind::journal_data : ext4::Kind::reserved}))
            return -TU_ENOMEM;
        if (journal) {
            if (!work_->journal_map.add({logical, length, physical, ext4::Kind::journal_data}))
                return -TU_ENOMEM;
        } else {
            // The offline checker drains live orphan entries before admission.
            for (unsigned n = 0; n < length; ++n) {
                const uint64_t block = physical + n;
                auto* raw = work_->scratch;
                if (bytes(block * block_bytes_, raw, block_bytes_) ||
                    u32(raw + block_bytes_ - ext4::orphan_tail) != ext4::orphan_magic)
                    return -TU_EIO;
                if (checksums_.enabled && slots.checksum(block, raw) != u32(raw + block_bytes_ - 4))
                    return -TU_EIO;
                slots.blocks[logical + n].physical = block;
                for (unsigned off = 0; off < block_bytes_ - ext4::orphan_tail; off += 4)
                    if (u32(raw + off))
                        return -TU_EIO;
            }
        }
        logical += length;
    }
    if (journal) {
        if (!work_->journal_map.seal())
            return -TU_EIO;
        journal_blocks_ = count;
    }
    return work_->zones.seal() ? 0 : -TU_EIO;
}

long Volume::check_directory(const Inode& node, uint64_t logical, const uint8_t* raw) const {
    if (!checksums_.enabled)
        return 0;
    const unsigned base = !(node.flags & htree::indexed)              ? 0
                          : !logical                                  ? 32
                          : !u32(raw) && u16(raw + 4) == block_bytes_ ? 8
                                                                      : 0;
    uint32_t expected;
    if (!checksums_.directory(checksums_.inode_seed(node.number, node.generation), raw,
                              block_bytes_, base, expected) ||
        u32(raw + block_bytes_ - 4) != expected)
        return -TU_EIO;
    return 0;
}
}

namespace kernel::ext2 {
// Even a short readdir probe must authenticate the entire containing block.
long Volume::read_directory(const Inode& directory, uint64_t offset, uint8_t* out,
                            size_t bytes_to_read) const {
    uint8_t scratch[4096];
    while (bytes_to_read) {
        const auto logical = offset / block_bytes_;
        const auto within = offset % block_bytes_;
        const auto left = block_bytes_ - within;
        const auto amount = bytes_to_read < left ? bytes_to_read : left;
        auto* block = amount == block_bytes_ ? out : scratch;
        uint64_t physical;
        if (auto e = map(directory, logical, physical))
            return e;
        if (!physical || bytes(uint64_t(physical) * block_bytes_, block, block_bytes_))
            return -TU_EIO;
        if (auto e = check_directory(directory, logical, block))
            return e;
        if (block != out)
            __builtin_memcpy(out, block + within, amount);
        out += amount;
        offset += amount;
        bytes_to_read -= amount;
    }
    return 0;
}
}
