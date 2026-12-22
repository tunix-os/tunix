// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/file_layout.hpp>
#include <kernel/file_extents.hpp>
#include <kernel/partition.hpp>
#include <kernel/posix_acl.hpp>
#include <kernel/ext2_htree.hpp>
#include <kernel/ext4.hpp>
#include <kernel/xattr.hpp>
#include <tunix/abi.h>
#include <tunix/file_attributes.h>

namespace kernel::ext2 {
/// On-disk EXT2_FT_* values shared by linear and indexed directory records.
constexpr unsigned file_type(uint16_t mode) {
    switch (mode & TU_S_IFMT) {
    case TU_S_IFREG:
        return 1;
    case TU_S_IFDIR:
        return 2;
    case TU_S_IFIFO:
        return 5;
    case TU_S_IFSOCK:
        return 6;
    case TU_S_IFLNK:
        return 7;
    default:
        return 0;
    }
}

/// Explicit admission prevents inadvertently opening an ext4 journal as plain ext2.
enum class Format { ext2, ext4 };

/** Choose an admission path for an unidentified ext volume. Pass the decoded
 * s_feature_incompat word. A hint never authorizes a mount or substitutes for
 * Volume::open. In particular, never retry a rejected ext4 image as ext2. */
constexpr Format format_hint(uint32_t incompat) {
    return (incompat & ext4::extents) ? Format::ext4 : Format::ext2;
}

constexpr const char* format_name(Format format) {
    return format == Format::ext4 ? "ext4" : "ext2";
}

namespace detail {
void* allocate(size_t bytes, size_t alignment);
void deallocate(void*);

/// Common inode records fit in the object. Only large records need a heap charge.
struct InodeRecord {
    uint8_t local[256];
    uint8_t* data;

    explicit InodeRecord(size_t bytes)
        : data(bytes > sizeof(local) ? static_cast<uint8_t*>(allocate(bytes, 8)) : local) {}

    ~InodeRecord() {
        if (data != local)
            deallocate(data);
    }

    InodeRecord(const InodeRecord&) = delete;
    InodeRecord& operator=(const InodeRecord&) = delete;
};
}

struct Group {
    uint64_t block_bitmap, inode_bitmap, table, prefix_end;
    uint16_t initial_flags = 0;
    /// Immutable mount-time bitmap hashes. First access must verify before
    /// trusting or changing a bit. Later edits own the live checksum pair.
    uint32_t block_sum = 0, inode_sum = 0;
    mutable uint8_t verified = 0; ///< Independent bits for block and inode admission.
};

/** Next-fit cursors protected by the allocation group's lease. Windows live
 * on each active inode, so a group needs no table of speculative owners. */
struct AllocationHints {
    uint32_t inode_hint = 0; ///< Advisory next inode slot. Always check the live bitmap.

    // Other groups can sample a cursor without joining the lease set.
    // It ranks candidates only. A writer still holds the group's lease
    // before advancing the cursor or trusting any part of the bitmap.
    uint32_t cursor() const {
        return __atomic_load_n(&hint_, __ATOMIC_RELAXED);
    }

    void suggest(uint32_t bit) {
        __atomic_store_n(&hint_, bit, __ATOMIC_RELAXED);
    }

private:
    uint32_t hint_ = 0;
};

struct Workspace {
    Workspace() = default;
    ~Workspace();
    Workspace(const Workspace&) = delete;
    Workspace& operator=(const Workspace&) = delete;

    /// Resize after validating the superblock. No published volume may borrow it.
    bool prepare_geometry(unsigned groups);
    /// Only writable mounts need locality state.
    bool prepare_reservations(unsigned groups);

    Group* groups = nullptr;
    ext4::Zones zones;
    ext4::OrphanFile orphans;
    ext4::Placement placement;
    ext4::Zones journal_map; ///< Sorted by logical block; owner is the physical start.
    // Disposable direct-mapped hints. A collision triggers full validation,
    // and has no bearing on the number of directories that can be active.
    static constexpr unsigned proof_slots = 64;
    using IndexProofs = uint64_t[proof_slots];
    IndexProofs validated{};                 ///< Structural edits withdraw the affected directory.
    AllocationHints* reservations = nullptr; ///< Protected by each group's lease.
    uint8_t scratch[4096]; // Open-time only; ordinary concurrent reads use local scratch.
};

/// Ext4 extends a signed 32-bit seconds field with two epoch bits and
/// nanoseconds. Check each field against the inode's own i_extra_isize.
/// Legacy Tunix ext2 uses whole, unsigned seconds.
struct Timestamp {
    int64_t seconds;
    uint32_t nanos;

    constexpr Timestamp(int64_t s = 0, uint32_t ns = 0) : seconds(s), nanos(ns) {}

    constexpr Timestamp(tunix_timespec t) : Timestamp(t.tv_sec, uint32_t(t.tv_nsec)) {}

    /// Decode one admitted inode record. Invalid fractions return EIO.
    long load(Format, const uint8_t* raw, unsigned bytes, unsigned base, unsigned extra);
    /// Store an exact epoch or return EOVERFLOW. Drop fractions for short
    /// records in both the cached inode and its disk image.
    long store(Format, uint8_t* raw, unsigned bytes, unsigned base, unsigned extra);
};

struct Inode {
    uint32_t number = 0, uid = 0, gid = 0;
    Timestamp atime, mtime, ctime;
    uint64_t sectors = 0; ///< Allocated 512-byte sectors, including xattrs and tree blocks.
    uint32_t flags = 0, generation = 0;
    uint64_t xattr = 0;
    uint16_t mode = 0, links = 0;
    uint64_t size = 0;
    uint32_t blocks[15]{};
    char inline_link[60]{};
    bool fast_link = false;
    /// Imported security.capability. Never grants Tunix rights. Retire it
    /// durably before a different executable can be visible on Linux.
    bool file_capability = false;
    /// Runtime-only position while unlinked or shrinking. UINT64_MAX
    /// selects the classic s_last_orphan chain when there is no free slot.
    uint64_t orphan_slot = UINT64_MAX;
    /// Only an edit preserving a fully validated HTree can set this on its
    /// private directory snapshot. An inode read from the medium starts cold.
    bool index_proven = false;
    uint32_t allocation_group = UINT32_MAX; ///< In-memory locality hint; never encoded on disk.
    uint32_t allocation_next = 0,
             allocation_end = 0; ///< Advisory interval within allocation_group.
    security::PosixAcl access, defaults;

    static constexpr unsigned protected_flags = TU_FS_IMMUTABLE_FL | TU_FS_APPEND_FL;
    static constexpr unsigned advisory_flags = TU_FS_NOATIME_FL | TU_FS_NODUMP_FL;
    static constexpr unsigned sync_flags = TU_FS_SYNC_FL | TU_FS_DIRSYNC_FL;
    static constexpr unsigned directory_flags = TU_FS_DIRSYNC_FL | TU_FS_TOPDIR_FL;
    // Keep decoded flags and the setter in agreement. Otherwise an inode can
    // be usable in the cache, yet unreadable after eviction or a cold mount.
    static constexpr unsigned ordinary_flags =
        protected_flags | advisory_flags | sync_flags | TU_FS_TOPDIR_FL;
    static constexpr unsigned data_policy = TU_FS_JOURNAL_DATA_FL;
    static constexpr unsigned layout_flags = htree::indexed | ext4::extent_inode;
    static_assert(TU_FS_INDEX_FL == htree::indexed && TU_FS_EXTENT_FL == ext4::extent_inode);

    /// Writes and metadata changes honor +S. Directory operations also honor +D.
    bool synchronous() const {
        return flags & TU_FS_SYNC_FL;
    }

    /// Overrides the default data mode of a journaled ext4 mount.
    bool journal_data() const {
        return flags & TU_FS_JOURNAL_DATA_FL;
    }

    bool directory_sync() const {
        return flags & sync_flags;
    }

    /// An addition is a write at the reserved EOF or a new directory entry.
    /// Other operations, including link removal, must preserve append-only state.
    long may_change(bool addition = false) const {
        if ((flags & TU_FS_IMMUTABLE_FL) || (!addition && (flags & TU_FS_APPEND_FL)))
            return -TU_EPERM;
        // No modification if another OS requires unsupported semantics.
        if (flags & ~(ordinary_flags | data_policy | layout_flags))
            return -TU_ENOTSUP;
        return 0;
    }
};

struct Entry {
    uint32_t inode = 0;
    uint8_t type = 0;
    uint64_t next = 0;
    char name[256]{};
};

// Stable read-only bytes and caller-owned geometry workspace must outlive Volume.
// Publication is all-or-none; open failures may overwrite the scratch workspace.
class Volume {
public:
    long open(partition::Reader, Workspace&, bool inspect_unclean = false,
              Format format = Format::ext2);
    long inode(uint32_t, Inode&) const;
    /// GET or LIST user.* under stable inode and layout admission. The buffer
    /// is kernel memory. Return bytes (including list separators) or -errno.
    long user_attribute(const Inode&, const vfs::UserAttribute&) const;
    /// Validated inode-record dependency, partition-relative; no media access.
    long inode_storage(uint32_t number, uint64_t& offset, size_t& bytes) const;
    long layout(const Inode&, uint64_t page, file_pages::Layout&) const;
    /// Up to 64 KiB of regular-file data/hole proof, including the rounded EOF
    /// page tail. Retain inode/lifecycle admission. Lookahead errors shorten a
    /// validated prefix; demand at the failing block still returns the error.
    long range(const Inode&, uint64_t offset, uint64_t maximum, file_pages::Range&) const;
    /// Return 1 if the range is within EOF and has no holes, 0 if it needs allocation,
    /// or a negative error. The caller retains inode and cache read admission.
    long has_storage(const Inode&, uint64_t offset, size_t bytes) const;
    /** SEEK_DATA/SEEK_HOLE over a stable regular inode in thread context.
     * Returns an absolute byte offset or ENXIO at/after EOF or for absent
     * data. Unwritten blocks read as holes until their first initialized write. */
    long seek_range(const Inode&, uint64_t offset, bool data) const;
    /// Report validated, partition-relative byte ranges under a read lease.
    /// Distinguish unwritten allocations from holes, including beyond EOF.
    long file_extents(const Inode&, vfs::FileExtents&) const;
    long read(const Inode&, uint64_t offset, void*, size_t) const;

    /** Scan one directory under a single stable read lease. The caller
     * keeps both objects alive and excludes mutations throughout this scope.
     * The window owns one decoded block and never pins a cache mapping. */
    class DirectoryScan {
    public:
        DirectoryScan(const Volume& volume, const Inode& directory)
            : volume_(volume), directory_(directory) {}

        /// Advance the physical byte cookie. Return 1, 0 at EOF or negative errno.
        long next(uint64_t& cursor, Entry&);

    private:
        const Volume& volume_;
        const Inode& directory_;
        uint64_t base_ = UINT64_MAX;
        uint8_t block_[4096]; ///< Largest block admitted by Volume::open().
    };

    /// Read a single entry without retaining any state between calls.
    long next(const Inode& directory, uint64_t& cursor, Entry&) const;

    struct DirectoryMatch {
        uint32_t inode;
        uint8_t type;
        uint64_t offset;
    };

    /** A validated spare directory record. Reusable only with the exact
     * missing name and an unchanged parent epoch. No cache page is pinned. */
    class Vacancy {
        friend class Volume;
        friend class Mutator;
        uint64_t offset_ = UINT64_MAX;

    public:
        bool available() const {
            return offset_ != UINT64_MAX;
        }
    };

    /// Directory data is stable under lifecycle read admission. Inode loading
    /// and canonical VFS publication can then take their own admission.
    /// On ENOENT an optional vacancy identifies room for this exact name.
    long lookup_entry(const Inode& directory, const char*, DirectoryMatch&,
                      Vacancy* = nullptr) const;
    long load_entry(const DirectoryMatch&, Inode&) const;
    long lookup(const Inode& directory, const char*, Inode&) const;

    unsigned block_bytes() const {
        return block_bytes_;
    }

    Format format() const {
        return format_;
    }

    /// Storage defaults only. Security and namespace policy always come from the mount.
    unsigned journal_defaults() const {
        return journal_defaults_;
    }

    bool journaled() const {
        return compat_ & ext4::journal;
    }

    bool fast_commit() const {
        return compat_ & ext4::fast_commit;
    }

    /** Immutable totals from validated group descriptors. These are current
     * only on a read-only volume or while starting the writable mount. */
    struct FreeCounts {
        uint64_t blocks = 0;
        uint32_t inodes = 0;
    };

    FreeCounts initial_free() const {
        return initial_free_;
    }

    /// Maximum representable file length. Individual legacy inodes retain the indirect limit.
    uint64_t max_file_size(const Inode& inode) const {
        if (inode.flags & ext4::extent_inode)
            return uint64_t(UINT32_MAX) * block_bytes_;
        const uint64_t pointers = block_bytes_ / 4;
        const uint64_t blocks =
            12 + pointers + pointers * pointers + pointers * pointers * pointers;
        return blocks * block_bytes_;
    }

    /** Exclusive punch boundary in bytes, for an admitted interval starting
     * inside the file. As in Linux ext4_punch_hole, a range crossing EOF
     * releases the last partial block and any reservation through that page.
     * Keep cache retirement and the on-disk edit on identical boundaries. */
    uint64_t punch_end(const Inode& inode, uint64_t end) const {
        if (end <= inode.size)
            return end;
        constexpr auto page = file_pages::page_bytes;
        const auto limit = max_file_size(inode);
        const auto after_eof = inode.size + page - inode.size % page;
        return after_eof < limit ? after_eof : limit;
    }

    /// LARGE_DIR adds i_size_high. The HTree address field still spans 28 bits.
    uint64_t max_directory_size(const Inode& inode) const {
        const auto file_size = max_file_size(inode);
        const auto encoded = incompat_ & ext4::large_dir
                                 ? uint64_t(htree::max_blocks) * block_bytes_
                                 : uint64_t(UINT32_MAX) & ~(uint64_t(block_bytes_) - 1);
        return file_size < encoded ? file_size : encoded;
    }

    uint64_t blocks() const {
        return blocks_;
    }

    uint32_t inodes() const {
        return inodes_;
    }

    unsigned descriptor_blocks() const {
        return (uint64_t(group_count_) * checksums_.descriptor_bytes + block_bytes_ - 1) /
               block_bytes_;
    }

private:
    friend class Mutator;
    long load(partition::Reader, Workspace&, bool inspect_unclean, Format, bool writable);
    Format format_ = Format::ext2;
    unsigned journal_defaults_ = 0;
    ext4::Checksums checksums_;
    uint32_t classic_gdt_ = 0; ///< Descriptor blocks preceding s_first_meta_bg.
    uint32_t backups_[2]{};    ///< Explicit sparse_super2 copies from the superblock.
    bool has_super(uint32_t group) const;

    unsigned link_limit() const {
        return format_ == Format::ext4 ? 65000 : UINT16_MAX;
    }

    bool uncounted(const Inode& dir) const {
        return (readonly_ & ext4::dir_nlink) && (dir.flags & htree::indexed);
    }

    uint64_t sector_limit() const {
        return readonly_ & ext4::huge_file ? (uint64_t(1) << 48) - 1 : UINT32_MAX;
    }

    FreeCounts initial_free_;
    uint32_t first_inode_ = 11; ///< s_first_ino, after the reserved system inodes.

    bool ordinary_inode(uint32_t number) const {
        return number >= first_inode_ && number <= inodes_ && number != journal_inode_ &&
               number != orphan_inode_;
    }

    uint32_t orphan_inode_ = 0, journal_inode_ = 0, journal_blocks_ = 0;
    uint16_t extra_bytes_ = 0;
    uint8_t uuid_[16]{};
    partition::Reader reader_{};
    const Group* groups_ = nullptr;
    Workspace* work_ = nullptr;
    // An edit selects private proof storage so staged bytes never authenticate
    // committed media. Null selects Workspace's shared immutable-view cache.
    Workspace::IndexProofs* staged_indexes_ = nullptr;
    /// Only the edit owner touches private proofs; false means the table is empty.
    mutable bool staged_indexes_live_ = false;
    uint32_t hash_seed_[4]{};
    unsigned default_hash_ = 1;
    bool unsigned_hash_ = false;
    uint64_t bytes_ = 0, blocks_ = 0;
    uint32_t block_bytes_ = 0, inodes_ = 0, first_ = 0, per_group_ = 0, inodes_per_group_ = 0,
             group_count_ = 0, inode_bytes_ = 0, table_blocks_ = 0, incompat_ = 0, compat_ = 0,
             readonly_ = 0, reserved_gdt_ = 0, resize_indirect_ = 0;
    long bytes(uint64_t, void*, size_t) const;

    // Read-side windows live for one admitted walk. Mutable edits instead borrow
    // their private staged metadata, never publishing those references to readers.
    long attribute_extent(const Inode&, vfs::FileExtents&) const;

    struct MappingScratch {
        struct Window {
            uint64_t offset = UINT64_MAX;
            uint8_t data[256];
        } windows[4];

        unsigned next = 0;
        uint64_t first = 0, end = 0; ///< Validated indirect leaf, or an absent subtree.
        uint32_t leaf = 0, ancestors[3]{};
        unsigned ancestors_used = 0;
        uint64_t unwritten_start = 0; ///< Reserved backing, invisible until initialized.
        uint64_t extent_start = 0;    ///< First physical block in the proven extent, 0 for holes.
        // Same walk and lease as the bitmap sample. Never crosses a group,
        // system zone, clear allocation bit or the end of the physical extent.
        uint64_t allocated_first = 0, allocated_end = 0;
    };

    long (*metadata_)(void*, uint64_t block, const uint8_t*&) = nullptr;
    void* metadata_context_ = nullptr;
    long metadata(uint64_t offset, void*, size_t, MappingScratch*) const;
    long allocated(uint64_t block, MappingScratch* = nullptr) const;
    long map(const Inode&, uint64_t logical, uint64_t& physical, MappingScratch* = nullptr) const;
    bool structural(uint64_t block) const;

    unsigned descriptors_per_block() const {
        return block_bytes_ / checksums_.descriptor_bytes;
    }

    /// Primary descriptor group or UINT32_MAX for ordinary and backup blocks.
    unsigned descriptor_group(uint64_t block) const;
    uint64_t descriptor_offset(unsigned group) const;
    unsigned group_prefix(unsigned group) const;
    long open_ext4(const uint8_t* super);
    long open_groups();
    /// Check a group's original bitmap on first use under its existing lease.
    /// Optional sample must contain the complete block read by the caller.
    long verify_bitmap(unsigned group, bool inode, const uint8_t* sample = nullptr) const;
    long system_file(uint32_t number, bool journal);
    long load_inode(uint32_t, Inode&, bool system) const;
    long check_extent(const Inode&, const uint8_t*, bool root, unsigned depth, uint32_t lower,
                      uint64_t upper, bool verify = true) const;
    long extent_map(const Inode&, uint64_t, uint64_t&, MappingScratch*, bool system = false) const;
    long read_directory(const Inode&, uint64_t, uint8_t*, size_t) const;
    long check_directory(const Inode&, uint64_t logical, const uint8_t*) const;

    unsigned leaf_bytes() const {
        return block_bytes_ - (checksums_.enabled ? ext4::leaf_tail : 0);
    }

    long resize_layout();
    void invalidate_indexes();
    void invalidate_directory(uint32_t inode);
    long index_cursor(const Inode&, htree::Cursor&) const;
    long validate_index(const Inode&, htree::Cursor&) const;

    struct Space {
        unsigned offset, used, bytes;
    };

    /// Probe the complete collision chain for a name and optionally a slot.
    /// On return cursor, leaf and slot describe the same validated block.
    long probe(htree::Cursor&, uint32_t hash, const char*, unsigned length, uint8_t* leaf,
               DirectoryMatch* match, Space* slot) const;
    long indexed_lookup(const Inode&, const char*, DirectoryMatch&, Vacancy*) const;
    long load_attributes(const uint8_t* record, Inode&, const vfs::UserAttribute* = nullptr) const;
};
}
