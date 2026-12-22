// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block.hpp>
#if !__STDC_HOSTED__
#include <kernel/heap.hpp>
#include <kernel/storage_profile.hpp>
#else
#include <cstdlib>
#endif
#include <kernel/ext2.hpp>
#include <new>

namespace kernel::ext2 {
namespace {
// The space beyond i_extra_isize may already contain in-inode xattrs.
// Never infer a timestamp extension from s_inode_size alone.
bool extended_time(const uint8_t* raw, unsigned bytes, unsigned extra) {
    return extra + 4 <= bytes && extra + 4 <= 128u + htree::u16(raw + 128);
}
}

// Encoding follows ext4_{decode,encode}_extra_time in Linux fs/ext4/ext4.h.
// In particular 0xffffffff with epoch zero represents one second before 1970.
long Timestamp::load(Format format, const uint8_t* raw, unsigned bytes, unsigned base,
                     unsigned extra) {
    const auto lo = htree::u32(raw + base);
    nanos = 0;
    if (format == Format::ext2) {
        seconds = lo;
        return 0;
    }
    seconds = int32_t(lo);
    if (extended_time(raw, bytes, extra)) {
        const auto field = htree::u32(raw + extra);
        seconds += int64_t(field & 3) << 32;
        nanos = field >> 2;
    }
    return nanos < 1000000000 ? 0 : -TU_EIO;
}

long Timestamp::store(Format format, uint8_t* raw, unsigned bytes, unsigned base, unsigned extra) {
    if (nanos >= 1000000000)
        return -TU_EINVAL;
    if (format == Format::ext2) {
        if (seconds < 0 || seconds > UINT32_MAX)
            return -TU_EOVERFLOW;
        nanos = 0;
    } else {
        const bool extended = extended_time(raw, bytes, extra);
        const auto max = int64_t(INT32_MAX) + (extended ? (int64_t(3) << 32) : 0);
        if (seconds < INT32_MIN || seconds > max)
            return -TU_EOVERFLOW;
        if (extended) {
            const auto epoch = uint32_t((seconds - int32_t(seconds)) >> 32);
            htree::p32(raw + extra, (nanos << 2) | epoch);
        } else
            nanos = 0;
    }
    htree::p32(raw + base, uint32_t(seconds));
    return 0;
}

namespace detail {
void* allocate(size_t bytes, size_t alignment) {
#if __STDC_HOSTED__
    if (alignment > alignof(max_align_t))
        return nullptr;
    return std::malloc(bytes);
#else
    return memory::allocate(bytes, alignment);
#endif
}

void deallocate(void* pointer) {
#if __STDC_HOSTED__
    std::free(pointer);
#else
    memory::deallocate(pointer);
#endif
}
}

Workspace::~Workspace() {
    detail::deallocate(reservations);
    detail::deallocate(groups);
}

bool Workspace::prepare_geometry(unsigned count) {
    auto* storage = static_cast<Group*>(detail::allocate(sizeof(Group) * count, alignof(Group)));
    if (!storage)
        return false;
    detail::deallocate(groups);
    groups = storage;
    return true;
}

bool Workspace::prepare_reservations(unsigned count) {
    auto* storage = static_cast<AllocationHints*>(
        detail::allocate(sizeof(AllocationHints) * count, alignof(AllocationHints)));
    if (!storage)
        return false;
    for (unsigned i = 0; i < count; ++i)
        new (&storage[i]) AllocationHints{};
    detail::deallocate(reservations);
    reservations = storage;
    return true;
}

namespace {
uint16_t u16(const uint8_t* p) {
    return uint16_t(p[0]) | uint16_t(p[1]) << 8;
}

uint32_t u32(const uint8_t* p) {
    return u16(p) | uint32_t(u16(p + 2)) << 16;
}

bool power(uint32_t n, unsigned base) {
    while (n > 1 && n % base == 0)
        n /= base;
    return n == 1;
}

constexpr uint16_t symlink = 0120000;
}

bool Volume::has_super(uint32_t group) const {
    if (!group)
        return true;
    if (compat_ & ext4::sparse_super2)
        return group == backups_[0] || group == backups_[1];
    return !(readonly_ & 1) || power(group, 3) || power(group, 5) || power(group, 7);
}

// Linux descriptor_loc() and ext4_num_base_meta_blocks() distinguish
// the original contiguous descriptor array from distributed META_BG blocks.
// A converted volume can have both. Primary and backup copies need the same
// allocation protection, but only primary records participate in edits.
uint64_t Volume::descriptor_offset(unsigned group) const {
    const auto per = descriptors_per_block();
    const auto page = group / per;
    if (page < classic_gdt_)
        return uint64_t(first_ + 1) * block_bytes_ + uint64_t(group) * checksums_.descriptor_bytes;
    const auto first_group = page * per;
    const auto block = first_ + uint64_t(first_group) * per_group_ + has_super(first_group);
    return block * block_bytes_ + (group % per) * checksums_.descriptor_bytes;
}

unsigned Volume::descriptor_group(uint64_t block) const {
    if (block <= first_ || block >= blocks_)
        return UINT32_MAX;
    const auto index = block - (first_ + 1);
    if (index < classic_gdt_)
        return unsigned(index) * descriptors_per_block();
    if (!(incompat_ & ext4::meta_bg))
        return UINT32_MAX;
    const auto group = unsigned((block - first_) / per_group_);
    const auto per = descriptors_per_block();
    if (group % per || group / per < classic_gdt_)
        return UINT32_MAX;
    return first_ + uint64_t(group) * per_group_ + has_super(group) == block ? group : UINT32_MAX;
}

unsigned Volume::group_prefix(unsigned group) const {
    const unsigned super = has_super(group);
    const auto per = descriptors_per_block();
    if (group / per < classic_gdt_)
        return super ? 1 + classic_gdt_ + reserved_gdt_ : 0;
    // The first, second and last groups of a metablock group hold a copy,
    // even when that group does not contain a backup superblock.
    const auto member = group % per;
    return super + (member < 2 || member == per - 1);
}

long Volume::bytes(uint64_t offset, void* out, size_t count) const {
    if (!reader_.read || offset > bytes_ || count > bytes_ - offset)
        return -TU_EIO;
    return reader_.read(reader_.context, offset, out, count) ? 0 : -TU_EIO;
}

long Volume::open(partition::Reader reader, Workspace& work, bool inspect_unclean, Format format) {
    return load(reader, work, inspect_unclean, format, false);
}

long Volume::load(partition::Reader reader, Workspace& work, bool inspect_unclean, Format format,
                  bool writable) {
    if (reader_.read)
        return -TU_EBUSY;
    if (!reader.read || !block::supported_sector_bytes(reader.sector_bytes) || !reader.sectors ||
        reader.sectors > UINT64_MAX / reader.sector_bytes)
        return -TU_EINVAL;
    Volume v;
    v.reader_ = reader;
    v.bytes_ = reader.sectors * reader.sector_bytes;
    auto* s = work.scratch;
    if (v.bytes(1024, s, 1024))
        return -TU_EIO;
    if (u16(s + 56) != 0xef53 || (!inspect_unclean && u16(s + 58) != 1) || u32(s + 72) != 0 ||
        u32(s + 76) > 1 || u32(s + 24) > 2 || u32(s + 28) != u32(s + 24))
        return -TU_ENOTSUP;
    v.block_bytes_ = 1024u << u32(s + 24);
    // A filesystem block must be independently addressable by the device.
    // 512e remains supported; only the advertised logical sector size matters.
    if (v.block_bytes_ < reader.sector_bytes)
        return -TU_ENOTSUP;
    v.inodes_ = u32(s);
    v.blocks_ = u32(s + 4);
    v.first_ = u32(s + 20);
    v.per_group_ = u32(s + 32);
    v.inodes_per_group_ = u32(s + 40);
    const bool revision = u32(s + 76) == 1;
    v.inode_bytes_ = revision ? u16(s + 88) : 128;
    v.compat_ = revision ? u32(s + 92) : 0;
    v.incompat_ = revision ? u32(s + 96) : 0;
    v.readonly_ = revision ? u32(s + 100) : 0;
    v.format_ = format;
    if (format == Format::ext4) {
        if (auto error = v.open_ext4(s))
            return error;
    } else if ((v.compat_ & ~0x38u) || (v.incompat_ & ~2u) || (v.readonly_ & ~3u))
        return -TU_ENOTSUP;
    v.work_ = &work;
    for (unsigned i = 0; i < 4; ++i)
        v.hash_seed_[i] = u32(s + 236 + i * 4);
    v.default_hash_ = s[252];
    v.unsigned_hash_ = u32(s + 352) & 2;
    if ((v.compat_ & 0x20) && (v.default_hash_ > 5 || (u32(s + 352) & 3) == 3))
        return -TU_ENOTSUP;
    v.invalidate_indexes();
    v.reserved_gdt_ = u16(s + 206);
    if ((v.reserved_gdt_ && !(v.compat_ & 0x10)) || v.reserved_gdt_ > v.block_bytes_ / 4)
        return -TU_ENOTSUP;
    if (v.first_ != (v.block_bytes_ == 1024 ? 1u : 0u) || v.blocks_ <= v.first_ ||
        uint64_t(v.blocks_) * v.block_bytes_ > v.bytes_ || v.inodes_ < 11 || !v.per_group_ ||
        v.per_group_ > v.block_bytes_ * 8 || (v.per_group_ & 7) || u32(s + 36) != v.per_group_ ||
        !v.inodes_per_group_ || v.inodes_per_group_ > v.block_bytes_ * 8 ||
        (v.inodes_per_group_ & 7) || v.inode_bytes_ < 128 || v.inode_bytes_ > v.block_bytes_ ||
        (v.inode_bytes_ & (v.inode_bytes_ - 1)) || (revision && u32(s + 84) != v.first_inode_) ||
        u32(s + 8) > v.blocks_ || u32(s + 12) > v.blocks_ || u32(s + 16) > v.inodes_)
        return -TU_EINVAL;
    const auto groups = (v.blocks_ - v.first_ + v.per_group_ - 1) / v.per_group_;
    if (groups > UINT32_MAX)
        return -TU_ENOTSUP;
    v.group_count_ = uint32_t(groups);
    if ((uint64_t(v.inodes_) + v.inodes_per_group_ - 1) / v.inodes_per_group_ != v.group_count_)
        return -TU_ENOTSUP;
    // ext4_fill_super requires whole inode groups. Packed table lookups
    // and lazy initialization must agree on the first inode of every block.
    if (format == Format::ext4 && (uint64_t(v.inodes_per_group_) * groups != v.inodes_ ||
                                   v.inodes_per_group_ % (v.block_bytes_ / v.inode_bytes_)))
        return -TU_EIO;
    v.bytes_ = uint64_t(v.blocks_) * v.block_bytes_;
    v.table_blocks_ = uint32_t(
        (uint64_t(v.inodes_per_group_) * v.inode_bytes_ + v.block_bytes_ - 1) / v.block_bytes_);
    const auto descriptors = v.descriptor_blocks();
    // Reject an impossible primary metadata prefix before funding geometry
    // from a potentially corrupt group count.
    v.classic_gdt_ = v.incompat_ & ext4::meta_bg ? u32(s + 260) : descriptors;
    if (v.classic_gdt_ > descriptors)
        return -TU_EIO;
    const uint64_t prefix_blocks = v.group_prefix(0);
    if (prefix_blocks >= v.per_group_ || prefix_blocks >= v.blocks_ - v.first_)
        return -TU_EIO;
    // Even a policy probe needs a replayed view. Validate the superblock
    // and the partition bounds first so the guarded NVMe boot path can tell
    // "needs private recovery" from "invalid disk". No group, inode, or
    // directory metadata can be trusted until the checkpoint is consistent.
    if ((v.incompat_ & ext4::recover) || (v.readonly_ & ext4::orphan_present))
        return -TU_ENOTRECOVERABLE;
    if (u32(s + 232)) // Nonempty legacy orphan chain without journal recovery.
        return -TU_EINVAL;
    // s_log_groups_per_flex is a placement hint. As in Linux, ignore
    // invalid sizes rather than shifting by an untrusted exponent.
    const auto shift = (v.incompat_ & ext4::flex_bg) && s[372] <= 31 ? s[372] : 0;
    const bool place = writable && format == Format::ext4;
    if (!work.placement.prepare(place ? v.group_count_ : 0, shift) ||
        !work.prepare_geometry(v.group_count_))
        return -TU_ENOMEM;
    v.groups_ = work.groups;
    work.zones.reset();
    work.journal_map.reset();
    work.orphans.reset();
    if (auto error = v.open_groups())
        return error;
    if (auto error = v.resize_layout())
        return error;
    if (v.journal_inode_)
        if (auto error = v.system_file(v.journal_inode_, true))
            return error;
    if (v.orphan_inode_)
        if (auto error = v.system_file(v.orphan_inode_, false))
            return error;
    Inode root;
    if (auto error = v.inode(2, root))
        return error;
    if ((root.mode & TU_S_IFMT) != TU_S_IFDIR)
        return -TU_EIO;
    *this = v;
    return 0;
}

long Volume::open_groups() {
    auto& work = *work_;
    const auto& v = *this;
    for (uint32_t i = 0; i < v.group_count_; ++i) {
        // Traverse the primary table in block order. The packed neighbours
        // share a media read, even on raw boot and recovery probes.
        const auto offset = descriptor_offset(i);
        const auto within = offset % block_bytes_;
        if (!within && bytes(offset, work.scratch, block_bytes_))
            return -TU_EIO;
        uint8_t descriptor[64]{};
        __builtin_memcpy(descriptor, work.scratch + within, checksums_.descriptor_bytes);
        if (checksums_.groups() && checksums_.descriptor(i, descriptor) != u16(descriptor + 30))
            return -TU_EIO;
        // A group fits in one bitmap on the supported block sizes. Its
        // free-block, free-inode and used-directory counts fit the low words.
        if (u16(descriptor + 44) || u16(descriptor + 46) || u16(descriptor + 48) ||
            u16(descriptor + 50))
            return -TU_EIO;
        const uint64_t start = v.first_ + uint64_t(i) * v.per_group_;
        const uint64_t end = start + v.per_group_ < v.blocks_ ? start + v.per_group_ : v.blocks_;
        // Validate even on read-only or single-flex volumes where the
        // Orlov summaries are absent. As in ext4_percpu_param_init(), the
        // superblock counts can lag a journal replay. Sum each group once.
        const auto prefix = start + group_prefix(i);
        const auto free_blocks = u16(descriptor + 12);
        const auto free_inodes = u16(descriptor + 14);
        const auto directories = u16(descriptor + 16);
        const auto remaining = inodes_ - i * inodes_per_group_;
        const auto inodes = remaining < inodes_per_group_ ? remaining : inodes_per_group_;
        if (prefix >= end || free_blocks > end - prefix ||
            unsigned(free_inodes) + directories > inodes)
            return -TU_EIO;
        initial_free_.blocks += free_blocks;
        initial_free_.inodes += free_inodes;
        if (work.placement.active())
            work.placement.add({work.placement.index(i), free_blocks, free_inodes, directories});
        Group g{ext4::combine(u32(descriptor), u32(descriptor + 32)),
                ext4::combine(u32(descriptor + 4), u32(descriptor + 36)),
                ext4::combine(u32(descriptor + 8), u32(descriptor + 40)), prefix};
        if (checksums_.groups()) {
            g.initial_flags = u16(descriptor + 18);
            if ((g.initial_flags & ~7u) || (!i && (g.initial_flags & 3)) ||
                u16(descriptor + 28) > free_inodes ||
                ((g.initial_flags & ext4::inode_uninit) && free_inodes != inodes))
                return -TU_EIO;
        }
        if (checksums_.enabled) {
            g.block_sum = u16(descriptor + 24) | uint32_t(u16(descriptor + 56)) << 16;
            g.inode_sum = u16(descriptor + 26) | uint32_t(u16(descriptor + 58)) << 16;
        } else
            g.verified = ext4::inode_uninit; // No inode checksum on this format.
        // Uninitialized maps have no on-disk bytes to trust. Readers check
        // the current descriptor flags; first allocation synthesizes them.
        g.verified |= g.initial_flags & (ext4::block_uninit | ext4::inode_uninit);
        const bool flex = incompat_ & ext4::flex_bg;
        const auto floor = flex ? first_ : prefix;
        const auto limit = flex ? blocks_ : end;
        if (g.block_bitmap < floor || g.block_bitmap >= limit || g.inode_bitmap < floor ||
            g.inode_bitmap >= limit || g.table < floor || uint64_t(g.table) + table_blocks_ > limit)
            return -TU_EIO;
        new (&work.groups[i]) Group(g);
        using ext4::Kind;
        if ((prefix > start &&
             !work.zones.add({start, uint32_t(prefix - start), i, Kind::prefix})) ||
            !work.zones.add({g.block_bitmap, 1, i, Kind::blocks}) ||
            !work.zones.add({g.inode_bitmap, 1, i, Kind::inodes}) ||
            !work.zones.add({g.table, table_blocks_, i, Kind::table}))
            return -TU_ENOMEM;
    }
    if (!work.zones.seal())
        return -TU_EIO;

    // Admit the root group eagerly. Legacy ext2 also checks every structural
    // reservation at mount. Ext4 checks the remaining maps when first used,
    // as in Linux fs/ext4/{balloc,ialloc}.c. The complete zone index above
    // protects metadata even when FLEX_BG relocates it to a different group.
    for (uint32_t i = 0; i < (format_ == Format::ext4 ? 1u : group_count_); ++i) {
        if (auto error = verify_bitmap(i, false))
            return error;
        if (auto error = verify_bitmap(i, true))
            return error;
    }
    return 0;
}

long Volume::verify_bitmap(unsigned index, bool inode, const uint8_t* sample) const {
    const auto& g = groups_[index];
    const auto flag = inode ? ext4::inode_uninit : ext4::block_uninit;
    if (__atomic_load_n(&g.verified, __ATOMIC_ACQUIRE) & flag)
        return 0;

    // A cold read can run concurrently with another first reader. No fixed
    // scratch buffer is shared. Allocation paths already have a full sample.
    struct Scratch {
        uint8_t* data = nullptr;

        ~Scratch() {
            detail::deallocate(data);
        }
    } scratch;

    if (!sample) {
        scratch.data = static_cast<uint8_t*>(detail::allocate(block_bytes_, 8));
        if (!scratch.data)
            return -TU_ENOMEM;
        if (bytes((inode ? g.inode_bitmap : g.block_bitmap) * block_bytes_, scratch.data,
                  block_bytes_))
            return -TU_EIO;
        sample = scratch.data;
    }
    // Another editor may have admitted and then changed this bitmap before
    // our read acquired the lease. Never compare it to an obsolete checksum.
    if (__atomic_load_n(&g.verified, __ATOMIC_ACQUIRE) & flag)
        return 0;
    if (checksums_.enabled) {
        const auto size = (inode ? inodes_per_group_ : per_group_) / 8;
        auto sum = ext4::crc(checksums_.seed, sample, size);
        if (checksums_.descriptor_bytes == 32)
            sum &= 0xffff;
        if (sum != (inode ? g.inode_sum : g.block_sum))
            return -TU_EIO;
    }
    if (!inode) {
        const auto start = first_ + uint64_t(index) * per_group_;
        const auto end = start + per_group_ < blocks_ ? start + per_group_ : blocks_;
        const auto& zones = work_->zones;
        for (auto* z = zones.lower(start); z != zones.end() && z->start < end; ++z) {
            const auto limit = z->start + z->count;
            for (auto b = start > z->start ? start : z->start; b < end && b < limit; ++b)
                if (!(sample[(b - start) / 8] & (1u << ((b - start) % 8))))
                    return -TU_EIO;
        }
    }
    __atomic_fetch_or(&g.verified, flag, __ATOMIC_RELEASE);
    return 0;
}

long Volume::resize_layout() {
    if (!(compat_ & 0x10))
        return 0;
    // Inode 7 is structural metadata, never a user-visible regular file. Its
    // double-indirect page points to reserved primary GDT blocks; each contains
    // the corresponding backup addresses. Validate that exact bounded layout.
    uint8_t bit;
    auto* raw = work_->scratch;
    if (bytes(uint64_t(groups_[0].inode_bitmap) * block_bytes_, &bit, 1) || !(bit & (1u << 6)) ||
        bytes(uint64_t(groups_[0].table) * block_bytes_ + 6 * inode_bytes_, raw, inode_bytes_))
        return -TU_EIO;
    if (!checksums_.check_inode(7, raw, inode_bytes_) || (u16(raw) & TU_S_IFMT) != TU_S_IFREG ||
        u16(raw + 26) != 1 || u32(raw + 20) || u32(raw + 32) || u32(raw + 104))
        return -TU_EIO;
    for (unsigned i = 0; i < 15; ++i)
        if (i != 13 && u32(raw + 40 + i * 4))
            return -TU_EIO;
    const auto indirect = u32(raw + 40 + 13 * 4);
    if (!indirect)
        return reserved_gdt_ || u32(raw + 28) ? -TU_EIO : 0;
    if (auto error = allocated(indirect))
        return error;
    uint8_t pointers[4096], backups[4096];
    if (bytes(uint64_t(indirect) * block_bytes_, pointers, block_bytes_))
        return -TU_EIO;
    const unsigned count = block_bytes_ / 4;
    const auto descriptors = descriptor_blocks();
    unsigned copies = 0;
    for (unsigned g = 1; g < group_count_; ++g)
        copies += has_super(g);
    if (copies > count ||
        uint64_t(u32(raw + 28)) !=
            (1ull + uint64_t(reserved_gdt_) * (copies + 1)) * (block_bytes_ / 512))
        return -TU_EIO;
    for (unsigned at = 0; at < count; ++at) {
        const unsigned slot = (at + count - descriptors % count) % count;
        const uint32_t expected = slot < reserved_gdt_ ? first_ + 1 + descriptors + slot : 0;
        if (u32(pointers + at * 4) != expected)
            return -TU_EIO;
        if (!expected)
            continue;
        if (bytes(uint64_t(expected) * block_bytes_, backups, block_bytes_))
            return -TU_EIO;
        unsigned n = 0;
        for (unsigned g = 1; g < group_count_; ++g) {
            if (!has_super(g))
                continue;
            if (u32(backups + n++ * 4) != uint64_t(expected) + uint64_t(g) * per_group_)
                return -TU_EIO;
        }
        for (; n < count; ++n)
            if (u32(backups + n * 4))
                return -TU_EIO;
    }
    resize_indirect_ = indirect; // Exclude this non-prefix metadata page from ordinary I/O.
    return 0;
}

long Volume::metadata(uint64_t offset, void* output, size_t size, MappingScratch* scratch) const {
    if (metadata_) {
        const uint8_t* data;
        if (auto error = metadata_(metadata_context_, offset / block_bytes_, data))
            return error;
        __builtin_memcpy(output, data + offset % block_bytes_, size);
        return 0;
    }
    if (!scratch)
        return bytes(offset, output, size);
    const auto base = offset & ~uint64_t(255);
    for (const auto& window : scratch->windows)
        if (window.offset == base) {
            __builtin_memcpy(output, window.data + offset - base, size);
            return 0;
        }
    auto& window = scratch->windows[scratch->next++ % 4];
    window.offset = UINT64_MAX;
    if (auto error = bytes(base, window.data, sizeof(window.data)))
        return error;
    window.offset = base;
    __builtin_memcpy(output, window.data + offset - base, size);
    return 0;
}

bool Volume::structural(uint64_t block) const {
    if (block < first_ || block >= blocks_ || block == resize_indirect_)
        return true;
    if (format_ == Format::ext4)
        return work_->zones.find(block) != nullptr;
    const auto& g = groups_[(block - first_) / per_group_];
    return block < g.prefix_end || block == g.block_bitmap || block == g.inode_bitmap ||
           (block >= g.table && block - g.table < table_blocks_);
}

long Volume::allocated(uint64_t block, MappingScratch* scratch) const {
    if (scratch && block >= scratch->allocated_first && block < scratch->allocated_end)
        return 0;
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::ext2_validate);
#endif
    // File data, pointer blocks and external xattrs all use this gate. A block
    // being allocated does not make structural filesystem metadata file data.
    if (structural(block))
        return -TU_EIO;
    const auto group = (block - first_) / per_group_;
    const auto& g = groups_[group];
    if (auto error = verify_bitmap(group, false))
        return error;
    if (g.initial_flags & ext4::block_uninit) {
        uint8_t flags;
        if (auto e = bytes(descriptor_offset(group) + 18, &flags, 1))
            return e;
        if (flags & ext4::block_uninit)
            return -TU_EIO;
    }
    const auto bit = (block - first_) % per_group_;
    const uint64_t run = !scratch                ? 0
                         : scratch->extent_start ? scratch->extent_start
                                                 : scratch->unwritten_start;
    if (run && block >= run && block - run < scratch->end - scratch->first) {
        // One aligned bitmap word stays within both the filesystem block
        // and the read-side metadata window. Prove the contiguous prefix
        // only. A later hole or bad block must not reject a valid short read.
        uint64_t bits;
        if (auto e = metadata(g.block_bitmap * block_bytes_ + bit / 64 * 8, &bits, sizeof(bits),
                              scratch))
            return e;
        bits >>= bit % 64;
        if (!(bits & 1))
            return -TU_EIO;
        auto limit = block + (bits == UINT64_MAX ? 64 : __builtin_ctzll(~bits));
        const auto extent_end = run + (scratch->end - scratch->first);
        if (extent_end < limit)
            limit = extent_end;
        if (per_group_ - bit < limit - block)
            limit = block + per_group_ - bit;
        const auto* zone = work_->zones.lower(block);
        if (zone != work_->zones.end() && zone->start < limit)
            limit = zone->start;
        if (resize_indirect_ > block && resize_indirect_ < limit)
            limit = resize_indirect_;
        scratch->allocated_first = block;
        scratch->allocated_end = limit;
        return 0;
    }
    uint8_t value;
    if (auto error =
            metadata(uint64_t(g.block_bitmap) * block_bytes_ + bit / 8, &value, 1, scratch))
        return error;
    return value & (1u << (bit % 8)) ? 0 : -TU_EIO;
}

long Volume::inode(uint32_t number, Inode& output) const {
    return load_inode(number, output, false);
}

long Volume::load_inode(uint32_t number, Inode& output, bool system) const {
    if (!groups_ || !number || number > inodes_ ||
        (!system && number != 2 && !ordinary_inode(number)))
        return -TU_EIO;
    const auto index = (number - 1) / inodes_per_group_;
    if (auto error = verify_bitmap(index, true))
        return error;
    const auto& group = groups_[index];
    const auto local = (number - 1) % inodes_per_group_;
    if (group.initial_flags & ext4::inode_uninit) {
        uint8_t flags;
        if (bytes(descriptor_offset((number - 1) / inodes_per_group_) + 18, &flags, 1) ||
            (flags & ext4::inode_uninit))
            return -TU_EIO;
    }
    uint8_t bit;
    detail::InodeRecord record(inode_bytes_);
    auto* data = record.data;
    if (!data)
        return -TU_ENOMEM;
    if (bytes(uint64_t(group.inode_bitmap) * block_bytes_ + local / 8, &bit, 1) ||
        bytes(uint64_t(group.table) * block_bytes_ + uint64_t(local) * inode_bytes_, data,
              inode_bytes_))
        return -TU_EIO;
    if (!(bit & (1u << (local % 8))) || u32(data + 20) || !u16(data + 26))
        return -TU_EIO;
    if (!checksums_.check_inode(number, data, inode_bytes_))
        return -TU_EIO;
    Inode node;
    node.number = number;
    node.generation = u32(data + 100);
    node.mode = u16(data);
    const auto type = node.mode & TU_S_IFMT;
    if (type != TU_S_IFREG && type != TU_S_IFDIR && type != symlink && type != TU_S_IFIFO &&
        type != TU_S_IFSOCK)
        return -TU_ENOTSUP;
    const auto allowed = Inode::ordinary_flags | Inode::data_policy | htree::indexed |
                         ((incompat_ & ext4::extents) ? ext4::extent_inode : 0) |
                         ((readonly_ & ext4::huge_file) ? ext4::huge_inode : 0);
    if ((u32(data + 32) & ~allowed) ||
        ((u32(data + 32) & htree::indexed) && (!(compat_ & 0x20) || type != TU_S_IFDIR)))
        return -TU_ENOTSUP;
    if (u32(data + 112) || (u16(data + 116) && !(readonly_ & ext4::huge_file)) ||
        (u16(data + 118) && !(incompat_ & ext4::wide)))
        return -TU_ENOTSUP; // Fragments and out-of-volume high xattr addresses.
    node.uid = u16(data + 2) | uint32_t(u16(data + 120)) << 16;
    node.gid = u16(data + 24) | uint32_t(u16(data + 122)) << 16;
    if (node.uid == UINT32_MAX || node.gid == UINT32_MAX)
        return -TU_EIO;
    node.flags = u32(data + 32);
    if (node.journal_data() && !journaled())
        return -TU_ENOTSUP;
    node.xattr = ext4::combine(u32(data + 104), u16(data + 118));
    node.links = u16(data + 26);
    node.size = u32(data + 4);
    node.sectors = u32(data + 28) | (uint64_t(u16(data + 116)) << 32);
    if (node.flags & ext4::huge_inode) {
        // EXT4_HUGE_FILE_FL expresses i_blocks in filesystem blocks. Use
        // sector units internally and normalize the encoding at the next edit.
        node.sectors *= block_bytes_ / 512;
        node.flags &= ~ext4::huge_inode;
    }
    if (node.atime.load(format_, data, inode_bytes_, 8, 140) ||
        node.ctime.load(format_, data, inode_bytes_, 12, 132) ||
        node.mtime.load(format_, data, inode_bytes_, 16, 136))
        return -TU_EIO;
    if (type == TU_S_IFREG || (type == TU_S_IFDIR && (incompat_ & ext4::large_dir))) {
        if (type == TU_S_IFREG && u32(data + 108) && !(readonly_ & 2))
            return -TU_EIO;
        node.size |= uint64_t(u32(data + 108)) << 32;
    } else if (u32(data + 108))
        return -TU_ENOTSUP;
    if (node.size > max_file_size(node) ||
        (type == TU_S_IFDIR &&
         (!node.size || node.size % block_bytes_ || node.size > max_directory_size(node))) ||
        (type == symlink && (!node.size || node.size >= TU_PATH_MAX)))
        return -TU_EIO;
    const auto attribute = node.xattr;
    const unsigned attribute_sectors = attribute ? block_bytes_ / 512 : 0;
    // FIFO and socket inodes carry metadata. Their live data is kernel IPC state.
    if ((type == TU_S_IFIFO || type == TU_S_IFSOCK) &&
        (node.size || node.sectors != attribute_sectors))
        return -TU_EIO;
    if (node.sectors < attribute_sectors || node.sectors % (block_bytes_ / 512) ||
        node.sectors > uint64_t(blocks_) * (block_bytes_ / 512))
        return -TU_EIO;
    node.fast_link = type == symlink && node.sectors == attribute_sectors;
    if (node.flags & ext4::extent_inode) {
        if (node.fast_link || (type != TU_S_IFREG && type != TU_S_IFDIR && type != symlink) ||
            (node.sectors == attribute_sectors && u16(data + 42)))
            return -TU_EIO;
        __builtin_memcpy(node.blocks, data + 40, 60);
        uint64_t physical;
        if (auto error = extent_map(node, 0, physical, nullptr))
            return error;
    } else if (node.fast_link) {
        if (node.size > 60)
            return -TU_EIO;
        for (unsigned i = 0; i < node.size; ++i)
            node.inline_link[i] = char(data[40 + i]);
    } else {
        for (unsigned i = 0; i < 15; ++i) {
            node.blocks[i] = u32(data + 40 + 4 * i);
            if (node.blocks[i] && node.sectors == attribute_sectors)
                return -TU_EIO;
            if (node.blocks[i])
                if (auto error = allocated(node.blocks[i]))
                    return error;
        }
    }
    if (auto error = load_attributes(data, node))
        return error;
    output = node;
    return 0;
}

long Volume::map(const Inode& node, uint64_t logical, uint64_t& physical,
                 MappingScratch* scratch) const {
    if (node.flags & ext4::extent_inode)
        return extent_map(node, logical, physical, scratch);
    if (scratch && logical >= scratch->first && logical < scratch->end) {
        if (!scratch->leaf) {
            physical = 0;
            return 0;
        }
        uint8_t raw[4];
        if (auto error =
                metadata(uint64_t(scratch->leaf) * block_bytes_ + (logical - scratch->first) * 4,
                         raw, 4, scratch))
            return error;
        physical = u32(raw);
        for (unsigned i = 0; i < scratch->ancestors_used; ++i)
            if (physical && physical == scratch->ancestors[i])
                return -TU_EIO;
        return physical ? allocated(physical, scratch) : 0;
    }
#if !__STDC_HOSTED__
    // Count actual branch walks; validated leaf lookups stay in caller CPU time.
    storage_profile::Scope profile(storage_profile::Phase::ext2_map);
#endif
    const auto original = logical;
    // Select one branch at each level. Depth is bounded by the on-disk format,
    // while ancestor IDs prevent a pointer block from aliasing its own chain.
    const uint64_t n = block_bytes_ / 4;
    uint32_t block;
    unsigned depth;
    if (logical < 12) {
        physical = node.blocks[logical];
        return physical ? allocated(physical, scratch) : 0;
    }
    logical -= 12;
    if (logical < n) {
        block = node.blocks[12];
        depth = 1;
    } else if ((logical -= n) < n * n) {
        block = node.blocks[13];
        depth = 2;
    } else {
        logical -= n * n;
        if (logical >= n * n * n)
            return -TU_EIO;
        block = node.blocks[14];
        depth = 3;
    }
    uint32_t ancestors[3]{};
    unsigned used = 0;
    while (depth && block) {
        if (auto error = allocated(block, scratch))
            return error;
        ancestors[used++] = block;
        uint64_t stride = 1;
        for (unsigned i = 1; i < depth; ++i)
            stride *= n;
        uint8_t raw[4];
        if (auto error =
                metadata(uint64_t(block) * block_bytes_ + (logical / stride) * 4, raw, 4, scratch))
            return error;
        if (scratch && depth == 1) {
            scratch->leaf = block;
            scratch->first = original - logical;
            scratch->end = scratch->first + n;
            scratch->ancestors_used = used;
            for (unsigned i = 0; i < used; ++i)
                scratch->ancestors[i] = ancestors[i];
        }
        block = u32(raw);
        logical %= stride;
        for (unsigned i = 0; i < used; ++i)
            if (block && block == ancestors[i])
                return -TU_EIO;
        --depth;
    }
    if (scratch && depth && !block) {
        uint64_t span = 1;
        for (unsigned i = 0; i < depth; ++i)
            span *= n;
        scratch->first = original - logical;
        scratch->end = scratch->first + span;
        scratch->leaf = 0;
        scratch->ancestors_used = 0;
    }
    physical = block;
    return block ? allocated(block, scratch) : 0;
}

long Volume::inode_storage(uint32_t number, uint64_t& offset, size_t& bytes) const {
    if (!groups_ || !number || number > inodes_)
        return -TU_EINVAL;
    const auto group = (number - 1) / inodes_per_group_;
    const auto local = (number - 1) % inodes_per_group_;
    offset = uint64_t(groups_[group].table) * block_bytes_ + uint64_t(local) * inode_bytes_;
    bytes = inode_bytes_;
    return 0;
}

long Volume::range(const Inode& node, uint64_t offset, uint64_t maximum,
                   file_pages::Range& result) const {
    if (!groups_ || (node.mode & TU_S_IFMT) != TU_S_IFREG || !maximum || maximum > 65536 ||
        offset % 512 || maximum % 512 || offset > UINT64_MAX - maximum || node.size > INT64_MAX)
        return -TU_EINVAL;
    const auto page_end = (node.size / 4096 + bool(node.size % 4096)) * 4096;
    if (offset >= page_end)
        return -TU_EINVAL;
    if (maximum > page_end - offset)
        maximum = page_end - offset;
    const auto end = (node.size / block_bytes_ + bool(node.size % block_bytes_)) * block_bytes_;
    if (offset >= end) {
        result = {offset, maximum, 0, true};
        return 0;
    }
    MappingScratch scratch;
    uint64_t physical;
    if (auto error = map(node, offset / block_bytes_, physical, &scratch))
        return error;
    const auto within = offset % block_bytes_;
    auto bytes = maximum < block_bytes_ - within ? maximum : block_bytes_ - within;
    while (bytes < maximum && offset + bytes < end) {
        uint64_t next;
        if (map(node, (offset + bytes) / block_bytes_, next, &scratch))
            break; // Keep the validated prefix; a later demand observes the error.
        if (physical ? next != physical + (within + bytes) / block_bytes_ : next != 0)
            break;
        const auto amount = maximum - bytes < block_bytes_ ? maximum - bytes : block_bytes_;
        bytes += amount;
    }
    result = {offset, bytes, physical ? uint64_t(physical) * block_bytes_ + within : 0, !physical};
    return 0;
}

long Volume::file_extents(const Inode& node, vfs::FileExtents& cursor) const {
    const auto limit = max_file_size(node);
    if (cursor.next >= limit && !cursor.pending.fe_length)
        return -TU_EFBIG;
    if (cursor.attributes)
        return attribute_extent(node, cursor);
    const bool extent = node.flags & ext4::extent_inode;
    const auto stop = cursor.end < limit ? cursor.end : limit;
    const auto bound =
        extent ? limit / block_bytes_ : (node.size + block_bytes_ - 1) / block_bytes_;
    const auto end = (stop + block_bytes_ - 1) / block_bytes_;
    auto logical = cursor.next / block_bytes_;
    MappingScratch scratch;
    // Bound mapping work even on a legacy indirect file. A branch miss skips
    // its entire empty subtree. Extents use validated bitmap-word runs.
    for (unsigned steps = 0; logical < end && logical < bound && !cursor.full() && steps < 256;
         ++steps) {
        uint64_t physical;
        if (auto e = map(node, logical, physical, &scratch))
            return e;
        const auto unwritten = extent && scratch.unwritten_start;
        if (unwritten) {
            physical = scratch.unwritten_start + logical - scratch.first;
            if (auto e = allocated(physical, &scratch))
                return e;
        }
        uint64_t next = logical + 1;
        if (!physical) {
            if ((extent || !scratch.leaf) && scratch.end > logical)
                next = scratch.end;
        } else {
            if (extent && scratch.allocated_end > physical) {
                next = logical + scratch.allocated_end - physical;
                if (next > scratch.end)
                    next = scratch.end;
            }
            if (next > end)
                next = end;
            const auto flags = unwritten ? TU_FIEMAP_EXTENT_UNWRITTEN
                               : extent  ? 0u
                                         : TU_FIEMAP_EXTENT_MERGED;
            cursor.append(logical * block_bytes_, physical * block_bytes_,
                          (next - logical) * block_bytes_, flags);
        }
        logical = next;
    }
    cursor.next = logical * block_bytes_;
    if (logical >= end || logical >= bound)
        cursor.finish(logical >= bound);
    return 0;
}

long Volume::seek_range(const Inode& node, uint64_t offset, bool data) const {
    if (offset >= node.size)
        return -TU_ENXIO;
    MappingScratch scratch;
    while (offset < node.size) {
        const auto logical = offset / block_bytes_;
        uint64_t physical;
        if (auto error = map(node, logical, physical, &scratch))
            return error;
        if (bool(physical) == data)
            return long(offset);
        // Like Linux iomap seek, walk mappings, never file contents. Buffered
        // and mapped writes both initialize storage before publishing bytes.
        // An ext4 run or an absent indirect subtree has a proven end. A
        // populated indirect leaf may alternate holes and data at every slot.
        const auto next =
            ((node.flags & ext4::extent_inode) || !scratch.leaf) && scratch.end > logical
                ? scratch.end
                : logical + 1;
        offset = next * block_bytes_;
    }
    return data ? -TU_ENXIO : long(node.size);
}

long Volume::has_storage(const Inode& node, uint64_t offset, size_t bytes) const {
    if (offset > node.size || bytes > node.size - offset)
        return 0;
    if (!bytes)
        return 1;
    const auto last = (offset + bytes - 1) / block_bytes_;
    MappingScratch scratch;
    for (auto logical = offset / block_bytes_; logical <= last; ++logical) {
        uint64_t physical;
        if (auto error = map(node, logical, physical, &scratch))
            return error;
        if (!physical) {
            if (!scratch.unwritten_start)
                return 0;
            if (auto e = allocated(scratch.unwritten_start + logical - scratch.first, &scratch))
                return e;
        }
    }
    return 1;
}

long Volume::layout(const Inode& node, uint64_t page, file_pages::Layout& result) const {
    result = {};
    if (page > UINT64_MAX / 4096 || page * 4096 >= node.size)
        return -TU_EINVAL;
    for (unsigned offset = 0; offset < 4096 && page * 4096 + offset < node.size;
         offset += block_bytes_) {
        uint64_t physical;
        if (auto error = map(node, (page * 4096 + offset) / block_bytes_, physical))
            return error;
        if (physical)
            result.extents[result.count++] = {uint64_t(physical) * block_bytes_, offset,
                                              block_bytes_};
    }
    return 0;
}

long Volume::read(const Inode& node, uint64_t offset, void* output, size_t count) const {
    if (!groups_ || (!output && count) || offset > node.size || count > node.size - offset)
        return -TU_EINVAL;
    auto* out = static_cast<uint8_t*>(output);
    if (checksums_.enabled && (node.mode & TU_S_IFMT) == TU_S_IFDIR)
        return read_directory(node, offset, out, count);
    if (node.fast_link) {
        for (size_t i = 0; i < count; ++i)
            out[i] = uint8_t(node.inline_link[offset + i]);
        return 0;
    }
    MappingScratch scratch;
    while (count) {
        uint64_t physical;
        if (auto error = map(node, offset / block_bytes_, physical, &scratch))
            return error;
        const auto within = offset % block_bytes_;
        size_t size = count < block_bytes_ - within ? count : block_bytes_ - within;
        for (unsigned run = 1; run < 16 && size < count; ++run) {
            uint64_t next;
            if (auto error = map(node, offset / block_bytes_ + run, next, &scratch))
                return error;
            if (physical ? next != physical + run : next != 0)
                break;
            const auto amount = count - size < block_bytes_ ? count - size : block_bytes_;
            size += amount;
        }
        if (physical) {
            if (auto error = bytes(uint64_t(physical) * block_bytes_ + within, out, size))
                return error;
        } else {
            if ((node.mode & TU_S_IFMT) != TU_S_IFREG)
                return -TU_EIO;
            for (size_t i = 0; i < size; ++i)
                out[i] = 0;
        }
        offset += size;
        out += size;
        count -= size;
    }
    return 0;
}

long Volume::next(const Inode& directory, uint64_t& cursor, Entry& output) const {
    DirectoryScan scan(*this, directory);
    return scan.next(cursor, output);
}

long Volume::DirectoryScan::next(uint64_t& cursor, Entry& output) {
    const auto& directory = directory_;
    if ((directory.mode & TU_S_IFMT) != TU_S_IFDIR)
        return -TU_ENOTDIR;
    if (base_ == UINT64_MAX && (directory.flags & htree::indexed)) {
        htree::Cursor tree;
        if (auto error = volume_.index_cursor(directory, tree))
            return error;
    }

    // Directory records cannot span blocks. One read validates the entire
    // block (including an ext4 checksum) before exposing any header or name.
    // A seek cookie may point anywhere, including the last few bytes.
    const unsigned bytes = volume_.block_bytes_;
    if (!bytes || bytes > sizeof(block_))
        return -TU_EINVAL;
    while (cursor < directory.size) {
        const unsigned within = cursor % bytes;
        if (volume_.checksums_.enabled && within == volume_.leaf_bytes()) {
            cursor += ext4::leaf_tail;
            continue;
        }
        if (bytes - within < 8 || directory.size - cursor < 8)
            return -TU_EIO;
        const uint64_t base = cursor - within;
        if (base != base_) {
            const uint64_t left = directory.size - base;
            base_ = UINT64_MAX;
            if (auto e = volume_.read(directory, base, block_, left < bytes ? left : bytes))
                return e;
            base_ = base;
        }
        const auto* raw = block_ + within;
        const unsigned length = u16(raw + 4);
        const unsigned name = volume_.incompat_ & 2 ? raw[6] : u16(raw + 6);
        if (length < 8 || (length & 3) || length > bytes - within ||
            length > directory.size - cursor || name > 255 || name > length - 8)
            return -TU_EIO;
        Entry entry;
        entry.inode = u32(raw);
        entry.type = volume_.incompat_ & 2 ? raw[7] : 0;
        entry.next = cursor + length;
        if (!entry.inode) {
            cursor = entry.next;
            continue;
        }
        if (!name || entry.inode > volume_.inodes_ || entry.type > 7)
            return -TU_EIO;
        for (unsigned i = 0; i < name; ++i) {
            if (!raw[8 + i] || raw[8 + i] == '/')
                return -TU_EIO;
            entry.name[i] = char(raw[8 + i]);
        }
        cursor = entry.next;
        output = entry;
        return 1;
    }
    return cursor == directory.size ? 0 : -TU_EINVAL;
}

long Volume::lookup_entry(const Inode& directory, const char* name, DirectoryMatch& output,
                          Vacancy* vacancy) const {
    if (vacancy)
        *vacancy = {};
    if ((directory.mode & TU_S_IFMT) != TU_S_IFDIR)
        return -TU_ENOTDIR;
    if (directory.flags & htree::indexed)
        return indexed_lookup(directory, name, output, vacancy);

    // A linear directory has variable-length records confined to one block.
    // Map and read the block once, including for a failed name probe.
    DirectoryMatch match{};
    uint8_t block[4096];
    size_t wanted = 0;
    while (wanted <= 255 && name[wanted])
        ++wanted;
    Vacancy room;
    const auto needed = (8 + wanted + 3) & ~size_t(3);
    for (uint64_t base = 0; base < directory.size;) {
        const auto left = directory.size - base;
        const unsigned bytes = left < block_bytes_ ? unsigned(left) : block_bytes_;
        if (auto error = read(directory, base, block, bytes))
            return error;
        const unsigned limit = leaf_bytes();
        for (unsigned at = 0; at < limit;) {
            if (limit - at < 8)
                return -TU_EIO;
            const auto* p = block + at;
            const auto number = u32(p);
            const unsigned record = u16(p + 4), length = incompat_ & 2 ? p[6] : u16(p + 6);
            if (record < 8 || (record & 3) || record > limit - at || length > 255 ||
                length > record - 8)
                return -TU_EIO;
            if (vacancy && !room.available()) {
                const auto used = number ? (8 + length + 3) & ~3u : 0;
                if (record - used >= needed)
                    room.offset_ = base + at;
            }
            if (number) {
                const uint8_t type = incompat_ & 2 ? p[7] : 0;
                if (!length || number > inodes_ || type > 7)
                    return -TU_EIO;
                bool matches = length == wanted;
                for (unsigned i = 0; i < length; ++i) {
                    if (!p[8 + i] || p[8 + i] == '/')
                        return -TU_EIO;
                    if (matches && p[8 + i] != uint8_t(name[i]))
                        matches = false;
                }
                if (matches) {
                    if (match.inode)
                        return -TU_EIO;
                    match = {number, type, base + at};
                }
            }
            at += record;
        }
        base += bytes;
    }
    if (!match.inode) {
        if (vacancy)
            *vacancy = room;
        return -TU_ENOENT;
    }
    output = match;
    return 0;
}

long Volume::load_entry(const DirectoryMatch& match, Inode& output) const {
    Inode node;
    if (auto error = inode(match.inode, node))
        return error;
    if (match.type && match.type != file_type(node.mode))
        return -TU_EIO;
    output = node;
    return 0;
}

long Volume::lookup(const Inode& directory, const char* name, Inode& output) const {
    DirectoryMatch match;
    if (auto error = lookup_entry(directory, name, match))
        return error;
    return load_entry(match, output);
}
}
