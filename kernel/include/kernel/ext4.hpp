// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

// Linux v6.12 fs/ext4/ext4.h and Documentation/filesystems/ext4/ describe
// the little-endian disk ABI. JBD2 uses a separate, big-endian format.
namespace kernel::ext4 {
/// The mount option overrides the on-disk s_default_mount_opts data mode.
enum class DataMode { inherit, ordered, writeback, journal };
constexpr uint32_t journal = 0x4, sparse_super2 = 0x200, fast_commit = 0x400;
constexpr uint32_t stable_inodes = 0x800, orphan_file = 0x1000;
constexpr uint32_t meta_bg = 0x10, large_dir = 0x4000;
constexpr uint32_t recover = 0x4, extents = 0x40, wide = 0x80, flex_bg = 0x200, csum_seed = 0x2000;
constexpr uint32_t huge_file = 0x8, gdt_csum = 0x10, dir_nlink = 0x20;
constexpr uint32_t extra_isize = 0x40, metadata_csum = 0x400;
constexpr uint32_t orphan_present = 0x10000;
constexpr uint32_t orphan_magic = 0x0b10ca04;
constexpr unsigned orphan_tail = 8; ///< Little-endian magic followed by block CRC32C.
constexpr uint32_t huge_inode = 0x40000, extent_inode = 0x80000;
constexpr uint16_t inode_uninit = 1, block_uninit = 2, table_zeroed = 4;
constexpr uint16_t extent_magic = 0xf30a;
// ee_len 0x8000 is the longest initialized extent. Only larger values
// encode unwritten backing (Linux EXT_INIT_MAX_LEN and EXT_UNWRITTEN_MAX_LEN).
constexpr unsigned initialized_limit = 1u << 15, unwritten_limit = initialized_limit - 1;
constexpr unsigned max_depth = 5; // EXT4_MAX_EXTENT_DEPTH, excluding the inode root.
constexpr unsigned leaf_tail = 12, index_tail = 8;

/** Directory placement works in flex groups, like Linux find_group_orlov.
 * Keep only counts, charged once per flex group on a writable volume. The
 * directory edit owns exclusive admission. Publication of block-allocation
 * deltas shares the journal's domain gate. These summaries select an initial
 * group only: a live bitmap must always authorize the actual allocation. */
class Placement {
public:
    Placement() = default;
    Placement(const Placement&) = delete;
    Placement& operator=(const Placement&) = delete;
    ~Placement();

    /// Allocate from validated geometry. One flex needs no selection state.
    bool prepare(uint32_t groups, unsigned shift);

    bool active() const {
        return summaries_ != nullptr;
    }

    unsigned index(unsigned group) const {
        return group >> shift_;
    }

    struct Delta {
        unsigned index;
        int blocks, inodes, directories;
    };

    /// Apply descriptor counts at mount or the delta from a published edit.
    void add(Delta change);
    /** Return a starting group for a directory or its parent's group when
     * candidates are scarce. No allocation, bitmap reads or I/O. */
    unsigned start(unsigned parent, bool top, unsigned hash, unsigned blocks_per_group,
                   unsigned inodes_per_group) const;

private:
    struct Counts {
        uint64_t blocks, inodes, directories;
    };

    Counts* summaries_ = nullptr;
    Counts total_{};
    unsigned shift_ = 0, count_ = 0;
};

/// Compare a complete metadata record, including packed 12-byte extent entries.
/// Use unaligned loads without introducing a freestanding libc dependency.
inline bool same_record(const uint8_t* a, const uint8_t* b, unsigned bytes) {
    unsigned i = 0;
    for (; bytes - i >= 8; i += 8) {
        uint64_t left, right;
        __builtin_memcpy(&left, a + i, 8);
        __builtin_memcpy(&right, b + i, 8);
        if (left != right)
            return false;
    }
    for (; i < bytes; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

/// Extent records carry the high 16 bits separately. Superblock counts
/// and group addresses use a full upper word.
constexpr uint64_t combine(uint32_t lo, uint32_t hi) {
    return lo | (uint64_t(hi) << 32);
}

/// CRC32C without final inversion, as used for ext4 and JBD2 metadata.
uint32_t crc(uint32_t seed, const void* bytes, size_t length);

struct CrcStream {
    const uint8_t* data; ///< Resident bytes, unaligned starts allowed.
    uint32_t state;      ///< Initial seed on entry, uncomplemented CRC32C on return.
};

/** Advance three independent CRCs by length bytes each without copying.
 * The group width hides instruction latency. It imposes no limit on the
 * number of blocks or tags in a transaction. */
void crc_three(CrcStream (&streams)[3], size_t length);

/// Checksum domains bind records to a filesystem and, where applicable, an owner.
struct Checksums {
    uint32_t seed = 0;
    bool enabled = false; ///< Full metadata CRC32C.
    bool legacy = false;  ///< Legacy uninit_bg descriptor CRC16 only.
    uint16_t legacy_seed = 0;

    bool groups() const {
        return enabled || legacy;
    }

    void enable_legacy(const uint8_t* uuid);
    unsigned descriptor_bytes = 32;
    uint32_t inode_seed(uint32_t number, uint32_t generation) const;
    uint32_t inode(uint32_t number, const uint8_t* raw, unsigned bytes) const;
    bool check_inode(uint32_t number, const uint8_t* raw, unsigned bytes) const;
    void seal_inode(uint32_t number, uint8_t* raw, unsigned bytes) const;
    uint16_t descriptor(uint32_t group, const uint8_t* raw) const;
    uint32_t attribute(uint64_t block, const uint8_t* raw, unsigned bytes) const;
    /// Index blocks cover the used prefix and dx_tail. Leaves cover all but dir_entry_tail.
    bool directory(uint32_t owner, const uint8_t* data, unsigned bytes, unsigned index_start,
                   uint32_t& result) const;
};

enum class Kind : uint8_t { prefix, blocks, inodes, table, reserved, journal_data };

struct Zone {
    uint64_t start;
    uint32_t count;
    uint64_t owner; ///< Group or journal logical block. The inverse map holds a physical block.
    Kind kind;
};

/** In-memory free list for the on-disk orphan file. The journal still
 * owns every actual block. Keep one small descriptor per validated block,
 * independent of the number of slots. Namespace exclusion covers edits. */
struct OrphanFile {
    struct Block {
        uint64_t physical;
        uint32_t next; ///< Next non-full block or UINT32_MAX.
        uint16_t free, hint;
    };

    OrphanFile() = default;
    ~OrphanFile();
    OrphanFile(const OrphanFile&) = delete;
    OrphanFile& operator=(const OrphanFile&) = delete;

    /// Allocate before mount, when offline recovery has emptied every slot.
    bool prepare(uint32_t count, unsigned bytes, uint32_t seed);
    void reset();
    /// The checksum binds the orphan inode, physical block and inode numbers.
    uint32_t checksum(uint64_t block, const uint8_t* data) const;
    /// Publish a prepared slot edit only after its journal admission succeeds.
    void publish(uint64_t slot, bool add);

    Block* blocks = nullptr;
    uint32_t count = 0;
    uint32_t available = UINT32_MAX;
    unsigned entries = 0; ///< Inode numbers per block, excluding the tail.
    uint32_t seed = 0;
};

/// Immutable after mount. FLEX_BG may place another group's metadata in this group.
/// Validate all physical intervals together before trusting allocation bitmaps.
class Zones {
public:
    Zones() = default;
    ~Zones();
    Zones(const Zones&) = delete;
    Zones& operator=(const Zones&) = delete;
    void reset();
    bool add(Zone);
    bool seal();
    const Zone* find(uint64_t block) const;
    /// First interval containing or following block, or end().
    const Zone* lower(uint64_t block) const;

    /// Only sealed records are searchable while constructing the next set.
    const Zone* end() const {
        return sorted_ ? zones_ + sorted_ : zones_;
    }

private:
    Zone* zones_ = nullptr;
    size_t count_ = 0, capacity_ = 0, sorted_ = 0;
};
}
