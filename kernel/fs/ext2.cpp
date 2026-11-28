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
    auto* storage = static_cast<AllocationWindows*>(
        detail::allocate(sizeof(AllocationWindows) * count, alignof(AllocationWindows)));
    if (!storage)
        return false;
    for (unsigned i = 0; i < count; ++i)
        new (&storage[i]) AllocationWindows{};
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

bool backup(uint32_t group, bool sparse) {
    return !sparse || group == 0 || power(group, 3) || power(group, 5) || power(group, 7);
}

constexpr uint16_t symlink = 0120000;
}

long Volume::bytes(uint64_t offset, void* out, size_t count) const {
    if (!reader_.read || offset > bytes_ || count > bytes_ - offset)
        return -TU_EIO;
    return reader_.read(reader_.context, offset, out, count) ? 0 : -TU_EIO;
}

long Volume::open(partition::Reader reader, Workspace& work, bool inspect_unclean) {
    if (reader_.read)
        return -TU_EBUSY;
    if (!reader.read || !block::supported_sector_bytes(reader.sector_bytes) ||
        !reader.sectors || reader.sectors > UINT64_MAX / reader.sector_bytes)
        return -TU_EINVAL;
    Volume v;
    v.reader_ = reader;
    v.bytes_ = reader.sectors * reader.sector_bytes;
    auto* s = work.scratch;
    if (v.bytes(1024, s, 1024))
        return -TU_EIO;
    if (u16(s + 56) != 0xef53 || (!inspect_unclean && u16(s + 58) != 1) || u32(s + 72) != 0 || u32(s + 76) > 1 ||
        u32(s + 24) > 2 || u32(s + 28) != u32(s + 24))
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
    // Plain ext2 only. Preserve resize metadata, but do not resize the volume.
    // No journal, extents,
    // checksums, inline file data or feature-dependent descriptor layouts.
    if ((v.compat_ & ~0x38u) || (v.incompat_ & ~2u) || (v.readonly_ & ~3u))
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
        (v.inodes_per_group_ & 7) || (v.inode_bytes_ != 128 && v.inode_bytes_ != 256) ||
        (v.inode_bytes_ & (v.inode_bytes_ - 1)) || (revision && u32(s + 84) != 11) ||
        u32(s + 12) > v.blocks_ || u32(s + 16) > v.inodes_ || u32(s + 232))
        return -TU_EINVAL;
    v.group_count_ = uint32_t((uint64_t(v.blocks_ - v.first_) + v.per_group_ - 1) / v.per_group_);
    if ((uint64_t(v.inodes_) + v.inodes_per_group_ - 1) / v.inodes_per_group_ != v.group_count_)
        return -TU_ENOTSUP;
    v.bytes_ = uint64_t(v.blocks_) * v.block_bytes_;
    v.table_blocks_ = uint32_t(
        (uint64_t(v.inodes_per_group_) * v.inode_bytes_ + v.block_bytes_ - 1) / v.block_bytes_);
    const auto descriptors = v.descriptor_blocks();
    // Reject an impossible primary metadata prefix before funding geometry
    // from a potentially corrupt group count.
    const uint64_t prefix_blocks = uint64_t(1) + descriptors + v.reserved_gdt_;
    if (prefix_blocks >= v.per_group_ || prefix_blocks >= v.blocks_ - v.first_)
        return -TU_EIO;
    if (!work.prepare_geometry(v.group_count_))
        return -TU_ENOMEM;
    v.groups_ = work.groups;
    for (uint32_t i = 0; i < v.group_count_; ++i) {
        uint8_t descriptor[32];
        if (v.bytes(uint64_t(v.first_ + 1) * v.block_bytes_ + uint64_t(i) * 32, descriptor, 32))
            return -TU_EIO;
        const uint64_t start = v.first_ + uint64_t(i) * v.per_group_;
        const uint64_t end = start + v.per_group_ < v.blocks_ ? start + v.per_group_ : v.blocks_;
        const auto prefix =
            start + (backup(i, v.readonly_ & 1) ? 1 + descriptors + v.reserved_gdt_ : 0);
        if (prefix >= end)
            return -TU_EIO;
        Group g{u32(descriptor), u32(descriptor + 4), u32(descriptor + 8), uint32_t(prefix)};
        if (g.prefix_end >= end || g.block_bitmap < g.prefix_end || g.block_bitmap >= end ||
            g.inode_bitmap < g.prefix_end || g.inode_bitmap >= end || g.table < g.prefix_end ||
            uint64_t(g.table) + v.table_blocks_ > end || g.block_bitmap == g.inode_bitmap ||
            (g.block_bitmap >= g.table && g.block_bitmap - g.table < v.table_blocks_) ||
            (g.inode_bitmap >= g.table && g.inode_bitmap - g.table < v.table_blocks_))
            return -TU_EIO;
        new (&work.groups[i]) Group(g);
        if (v.bytes(uint64_t(g.block_bitmap) * v.block_bytes_, s, v.block_bytes_))
            return -TU_EIO;
        // A metadata extent must be marked allocated as well as in range.
        auto marked = [&](uint64_t block) {
            const auto bit = block - start;
            return s[bit / 8] & (1u << (bit % 8));
        };
        for (uint64_t b = start; b < g.prefix_end; ++b)
            if (!marked(b))
                return -TU_EIO;
        for (uint64_t b = g.table; b < uint64_t(g.table) + v.table_blocks_; ++b)
            if (!marked(b))
                return -TU_EIO;
        if (!marked(g.block_bitmap) || !marked(g.inode_bitmap))
            return -TU_EIO;
    }
    if (auto error = v.resize_layout())
        return error;
    Inode root;
    if (auto error = v.inode(2, root))
        return error;
    if ((root.mode & TU_S_IFMT) != TU_S_IFDIR)
        return -TU_EIO;
    *this = v;
    return 0;
}

long Volume::resize_layout() {
    if (!(compat_ & 0x10))
        return 0;
    // Inode 7 is structural metadata, never a user-visible regular file. Its
    // double-indirect page points to reserved primary GDT blocks; each contains
    // the corresponding backup addresses. Validate that exact bounded layout.
    uint8_t raw[256], bit;
    if (bytes(uint64_t(groups_[0].inode_bitmap) * block_bytes_, &bit, 1) || !(bit & (1u << 6)) ||
        bytes(uint64_t(groups_[0].table) * block_bytes_ + 6 * inode_bytes_, raw, inode_bytes_))
        return -TU_EIO;
    if ((u16(raw) & TU_S_IFMT) != TU_S_IFREG || u16(raw + 26) != 1 || u32(raw + 20) ||
        u32(raw + 32) || u32(raw + 104))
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
        copies += backup(g, readonly_ & 1);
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
            if (!backup(g, readonly_ & 1))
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
        if (auto error = metadata_(metadata_context_, uint32_t(offset / block_bytes_), data))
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

long Volume::allocated(uint32_t block, MappingScratch* scratch) const {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::ext2_validate);
#endif
    // File data, pointer blocks and external xattrs all use this gate. A block
    // being allocated does not make structural filesystem metadata file data.
    if (block < first_ || block >= blocks_ || block == resize_indirect_)
        return -TU_EIO;
    const auto group = (block - first_) / per_group_;
    const auto& g = groups_[group];
    if (block < g.prefix_end || block == g.block_bitmap || block == g.inode_bitmap ||
        (block >= g.table && block - g.table < table_blocks_))
        return -TU_EIO;
    const auto bit = (block - first_) % per_group_;
    uint8_t value;
    if (auto error =
            metadata(uint64_t(g.block_bitmap) * block_bytes_ + bit / 8, &value, 1, scratch))
        return error;
    return value & (1u << (bit % 8)) ? 0 : -TU_EIO;
}

namespace {
long attribute_entries(const uint8_t* data, unsigned length, unsigned entry_start,
                       unsigned value_base, Inode& node, bool& defaults) {
    // Inode-body offsets are relative to the first entry; external offsets are
    // relative to the block header. Check one bounded representation for both.
    unsigned offset = entry_start, value_start = length;
    bool access = node.access.count != 0;
    while (offset + 4 <= value_start && u32(data + offset)) {
        if (offset + 16 > value_start)
            return -TU_EIO;
        const auto* e = data + offset;
        const unsigned name = e[0], index = e[1], location = value_base + u16(e + 2);
        const uint32_t size = u32(e + 8);
        const unsigned entry_length = (16 + name + 3) & ~3u;
        if (offset + entry_length + 4 > value_start || u32(e + 4) || (location & 3) ||
            location > length || size > length - location || !index)
            return -TU_EIO;
        for (unsigned j = 0; j < name; ++j)
            if (!e[16 + j])
                return -TU_EIO;
        if (size) {
            if (location < value_start)
                value_start = location;
            if (offset + entry_length + 4 > value_start)
                return -TU_EIO;
            // Earlier entries have already passed bounds and length checks.
            for (unsigned prior = entry_start; prior < offset;) {
                const unsigned start = value_base + u16(data + prior + 2);
                const auto previous_size = u32(data + prior + 8);
                if (previous_size && location < start + previous_size &&
                    start < location + size && (start != location || previous_size != size))
                    return -TU_EIO;
                prior += (16 + unsigned(data[prior]) + 3) & ~3u;
            }
        }
        if (index == 2 || index == 3) {
            if (name || (index == 2 ? access : defaults) || (node.mode & TU_S_IFMT) == symlink ||
                (index == 3 && (node.mode & TU_S_IFMT) != TU_S_IFDIR))
                return -TU_EIO;
            security::PosixAcl acl;
            if (auto error = security::PosixAcl::decode_ext2(data + location, size, acl))
                return error;
            if (index == 2) {
                if (!acl.matches_mode(node.mode))
                    return -TU_EIO;
                node.access = acl;
                access = true;
            } else {
                node.defaults = acl;
                defaults = true;
            }
        }
        offset += entry_length;
    }
    return offset + 4 <= value_start && !u32(data + offset) ? 0 : -TU_EIO;
}
}

long Volume::attributes(uint32_t block, Inode& node, bool& defaults) const {
    if (!(compat_ & 8))
        return -TU_EIO;
    if (auto error = allocated(block))
        return error;
    uint8_t data[4096];
    if (auto error = bytes(uint64_t(block) * block_bytes_, data, block_bytes_))
        return error;
    if (u32(data) != 0xea020000 || !u32(data + 4) || u32(data + 4) > 1024 || u32(data + 8) != 1)
        return -TU_EIO;
    for (unsigned i = 16; i < 32; i += 4)
        if (u32(data + i))
            return -TU_ENOTSUP;

    return attribute_entries(data, block_bytes_, 32, 0, node, defaults);
}

long Volume::inode(uint32_t number, Inode& output) const {
    if (!groups_ || !number || number > inodes_ || (number < 11 && number != 2))
        return -TU_EIO;
    const auto& group = groups_[(number - 1) / inodes_per_group_];
    const auto local = (number - 1) % inodes_per_group_;
    uint8_t bit, data[256]{};
    if (bytes(uint64_t(group.inode_bitmap) * block_bytes_ + local / 8, &bit, 1) ||
        bytes(uint64_t(group.table) * block_bytes_ + uint64_t(local) * inode_bytes_, data,
              inode_bytes_))
        return -TU_EIO;
    if (!(bit & (1u << (local % 8))) || u32(data + 20) || !u16(data + 26))
        return -TU_EIO;
    Inode node;
    node.number = number;
    node.mode = u16(data);
    const auto type = node.mode & TU_S_IFMT;
    if (type != TU_S_IFREG && type != TU_S_IFDIR && type != symlink && type != TU_S_IFIFO &&
        type != TU_S_IFSOCK)
        return -TU_ENOTSUP;
    if ((u32(data + 32) & ~0x310f8u) ||
        ((u32(data + 32) & htree::indexed) && (!(compat_ & 0x20) || type != TU_S_IFDIR)))
        return -TU_ENOTSUP;
    if (u32(data + 112) || data[116] || data[117])
        return -TU_ENOTSUP; // Fragment addressing is outside the admitted format.
    node.uid = u16(data + 2) | uint32_t(u16(data + 120)) << 16;
    node.gid = u16(data + 24) | uint32_t(u16(data + 122)) << 16;
    if (node.uid == UINT32_MAX || node.gid == UINT32_MAX)
        return -TU_EIO;
    node.flags = u32(data + 32);
    node.xattr = u32(data + 104);
    node.links = u16(data + 26);
    node.size = u32(data + 4);
    node.sectors = u32(data + 28);
    node.atime = u32(data + 8);
    node.ctime = u32(data + 12);
    node.mtime = u32(data + 16);
    if (type == TU_S_IFREG) {
        if (u32(data + 108) && !(readonly_ & 2))
            return -TU_EIO;
        node.size |= uint64_t(u32(data + 108)) << 32;
    } else if (u32(data + 108))
        return -TU_ENOTSUP;
    if (node.size > max_file_size() ||
        (type == TU_S_IFDIR &&
         (!node.size || node.size % block_bytes_ || node.size > max_directory_size())) ||
        (type == symlink && (!node.size || node.size >= TU_PATH_MAX)))
        return -TU_EIO;
    const auto attribute = u32(data + 104);
    const unsigned attribute_sectors = attribute ? block_bytes_ / 512 : 0;
    // FIFO and socket inodes carry metadata. Their live data is kernel IPC state.
    if ((type == TU_S_IFIFO || type == TU_S_IFSOCK) &&
        (node.size || node.sectors != attribute_sectors))
        return -TU_EIO;
    if (node.sectors < attribute_sectors || node.sectors % (block_bytes_ / 512) ||
        node.sectors > uint64_t(blocks_) * (block_bytes_ / 512))
        return -TU_EIO;
    node.fast_link = type == symlink && node.sectors == attribute_sectors;
    if (node.fast_link) {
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
    bool defaults = false;
    if (inode_bytes_ > 128) {
        // e2fsprogs can place ACLs here even on a plain ext2 image. Ignoring the
        // extra inode body would incorrectly authorize against mode bits alone.
        const unsigned extra = u16(data + 128);
        if ((extra & 3) || extra > inode_bytes_ - 128)
            return -TU_EIO;
        const auto start = 128 + extra;
        if (start + 4 <= inode_bytes_ && u32(data + start)) {
            if (!(compat_ & 8) || u32(data + start) != 0xea020000)
                return -TU_ENOTSUP;
            if (auto error =
                    attribute_entries(data, inode_bytes_, start + 4, start + 4, node, defaults))
                return error;
        }
    }
    if (attribute)
        if (auto error = attributes(attribute, node, defaults))
            return error;
    output = node;
    return 0;
}

long Volume::map(const Inode& node, uint64_t logical, uint32_t& physical,
                 MappingScratch* scratch) const {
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
    uint32_t physical;
    if (auto error = map(node, offset / block_bytes_, physical, &scratch))
        return error;
    const auto within = offset % block_bytes_;
    auto bytes = maximum < block_bytes_ - within ? maximum : block_bytes_ - within;
    while (bytes < maximum && offset + bytes < end) {
        uint32_t next;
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

long Volume::has_storage(const Inode& node, uint64_t offset, size_t bytes) const {
    if (offset > node.size || bytes > node.size - offset)
        return 0;
    if (!bytes)
        return 1;
    const auto last = (offset + bytes - 1) / block_bytes_;
    MappingScratch scratch;
    for (auto logical = offset / block_bytes_; logical <= last; ++logical) {
        uint32_t physical;
        if (auto error = map(node, logical, physical, &scratch))
            return error;
        if (!physical)
            return 0;
    }
    return 1;
}

long Volume::layout(const Inode& node, uint64_t page, file_pages::Layout& result) const {
    result = {};
    if (page > UINT64_MAX / 4096 || page * 4096 >= node.size)
        return -TU_EINVAL;
    for (unsigned offset = 0; offset < 4096 && page * 4096 + offset < node.size;
         offset += block_bytes_) {
        uint32_t physical;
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
    if (node.fast_link) {
        for (size_t i = 0; i < count; ++i)
            out[i] = uint8_t(node.inline_link[offset + i]);
        return 0;
    }
    MappingScratch scratch;
    while (count) {
        uint32_t physical;
        if (auto error = map(node, offset / block_bytes_, physical, &scratch))
            return error;
        const auto within = offset % block_bytes_;
        size_t size = count < block_bytes_ - within ? count : block_bytes_ - within;
        for (unsigned run = 1; run < 16 && size < count; ++run) {
            uint32_t next;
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
    if ((directory.mode & TU_S_IFMT) != TU_S_IFDIR)
        return -TU_ENOTDIR;
    if (directory.flags & htree::indexed) {
        htree::Cursor tree;
        if (auto error = index_cursor(directory, tree))
            return error;
    }
    while (cursor < directory.size) {
        uint8_t raw[8];
        if (auto error = read(directory, cursor, raw, sizeof(raw)))
            return error;
        const unsigned length = u16(raw + 4), name = incompat_ & 2 ? raw[6] : u16(raw + 6);
        if (length < 8 || (length & 3) || length > block_bytes_ - cursor % block_bytes_ ||
            length > directory.size - cursor || name > 255 || name > length - 8)
            return -TU_EIO;
        Entry entry;
        entry.inode = u32(raw);
        entry.type = incompat_ & 2 ? raw[7] : 0;
        entry.next = cursor + length;
        if (!entry.inode) {
            cursor = entry.next;
            continue;
        }
        if (!name || entry.inode > inodes_ || entry.type > 7)
            return -TU_EIO;
        if (auto error = read(directory, cursor + 8, entry.name, name))
            return error;
        for (unsigned i = 0; i < name; ++i)
            if (!entry.name[i] || entry.name[i] == '/')
                return -TU_EIO;
        cursor = entry.next;
        output = entry;
        return 1;
    }
    return cursor == directory.size ? 0 : -TU_EINVAL;
}

long Volume::lookup_entry(const Inode& directory, const char* name, DirectoryMatch& output) const {
    if ((directory.mode & TU_S_IFMT) != TU_S_IFDIR)
        return -TU_ENOTDIR;
    if (directory.flags & htree::indexed)
        return indexed_lookup(directory, name, output);

    // A linear directory has variable-length records confined to one block.
    // Map and read the block once, including for a failed name probe.
    DirectoryMatch match{};
    uint8_t block[4096];
    size_t wanted = 0;
    while (wanted <= 255 && name[wanted])
        ++wanted;
    for (uint64_t base = 0; base < directory.size;) {
        const auto left = directory.size - base;
        const unsigned bytes = left < block_bytes_ ? unsigned(left) : block_bytes_;
        if (auto error = read(directory, base, block, bytes))
            return error;
        for (unsigned at = 0; at < bytes;) {
            if (bytes - at < 8)
                return -TU_EIO;
            const auto* p = block + at;
            const auto number = u32(p);
            const unsigned record = u16(p + 4), length = incompat_ & 2 ? p[6] : u16(p + 6);
            if (record < 8 || (record & 3) || record > bytes - at || length > 255 ||
                length > record - 8)
                return -TU_EIO;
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
    if (!match.inode)
        return -TU_ENOENT;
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
