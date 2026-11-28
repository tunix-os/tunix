#pragma once
#include <kernel/file_layout.hpp>
#include <kernel/partition.hpp>
#include <kernel/posix_acl.hpp>
#include <kernel/ext2_htree.hpp>
#include <tunix/abi.h>

namespace kernel::ext2 {
/// On-disk EXT2_FT_* values shared by linear and indexed directory records.
constexpr unsigned file_type(uint16_t mode) {
    switch (mode & TU_S_IFMT) {
    case TU_S_IFREG: return 1;
    case TU_S_IFDIR: return 2;
    case TU_S_IFIFO: return 5;
    case TU_S_IFSOCK: return 6;
    case TU_S_IFLNK: return 7;
    default: return 0;
    }
}

namespace detail {
void* allocate(size_t bytes, size_t alignment);
void deallocate(void*);
}

struct Group {
    uint32_t block_bitmap, inode_bitmap, table, prefix_end;
};

/** Advisory windows, protected by the owning allocation-group lease (or the
 * legacy exclusive mutator). No bitmap bits, quota or persistent claims are
 * reserved. Collisions and low-space fallback may evict a hint at any time. */
struct AllocationWindows {
    uint32_t hint = 0; ///< Advisory starting bit for the next allocation.
    struct Window {
        uint32_t inode = 0, first = 0, next = 0, end = 0;
    } slots[8]{};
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
    uint64_t validated
        [64]{}; ///< Committed-directory proofs; structural edits invalidate only their directory.
    AllocationWindows* reservations = nullptr; ///< Protected by each group's lease.
    uint8_t scratch[4096]; // Open-time only; ordinary concurrent reads use local scratch.
};

struct Inode {
    uint32_t number = 0, uid = 0, gid = 0, sectors = 0, atime = 0, mtime = 0, ctime = 0;
    uint32_t flags = 0, xattr = 0;
    uint16_t mode = 0, links = 0;
    uint64_t size = 0;
    uint32_t blocks[15]{};
    char inline_link[60]{};
    bool fast_link = false;
    uint32_t allocation_group = UINT32_MAX; ///< In-memory locality hint; never encoded on disk.
    security::PosixAcl access, defaults;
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
    long open(partition::Reader, Workspace&, bool inspect_unclean = false);
    long inode(uint32_t, Inode&) const;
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
    long read(const Inode&, uint64_t offset, void*, size_t) const;
    long next(const Inode& directory, uint64_t& cursor, Entry&) const;

    struct DirectoryMatch {
        uint32_t inode;
        uint8_t type;
        uint64_t offset;
    };

    /// Directory data is stable under lifecycle read admission. Inode loading
    /// and canonical VFS publication can then take their own admission.
    long lookup_entry(const Inode& directory, const char*, DirectoryMatch&) const;
    long load_entry(const DirectoryMatch&, Inode&) const;
    long lookup(const Inode& directory, const char*, Inode&) const;

    unsigned block_bytes() const {
        return block_bytes_;
    }

    /// Largest byte length addressable by the direct and indirect block tree.
    uint64_t max_file_size() const {
        const uint64_t pointers = block_bytes_ / 4;
        const uint64_t blocks = 12 + pointers + pointers * pointers + pointers * pointers * pointers;
        return blocks * block_bytes_;
    }

    /// Directory sizes occupy a single 32-bit inode field, in whole blocks.
    uint64_t max_directory_size() const {
        const auto file_size = max_file_size();
        const auto encoded = uint64_t(UINT32_MAX) & ~(uint64_t(block_bytes_) - 1);
        return file_size < encoded ? file_size : encoded;
    }

    uint32_t blocks() const { return blocks_; }
    uint32_t inodes() const { return inodes_; }
    unsigned descriptor_blocks() const {
        return (uint64_t(group_count_) * 32 + block_bytes_ - 1) / block_bytes_;
    }

private:
    friend class Mutator;
    partition::Reader reader_{};
    const Group* groups_ = nullptr;
    Workspace* work_ = nullptr;
    // An edit selects private proof storage so staged bytes never authenticate
    // committed media. Null selects Workspace's shared immutable-view cache.
    uint64_t* staged_indexes_ = nullptr;
    /// Only the edit owner touches private proofs; false means the table is empty.
    mutable bool staged_indexes_live_ = false;
    uint32_t hash_seed_[4]{};
    unsigned default_hash_ = 1;
    bool unsigned_hash_ = false;
    uint64_t bytes_ = 0;
    uint32_t block_bytes_ = 0, blocks_ = 0, inodes_ = 0, first_ = 0, per_group_ = 0,
             inodes_per_group_ = 0, group_count_ = 0, inode_bytes_ = 0, table_blocks_ = 0,
             incompat_ = 0, compat_ = 0, readonly_ = 0, reserved_gdt_ = 0, resize_indirect_ = 0;
    long bytes(uint64_t, void*, size_t) const;

    // Read-side windows live for one admitted walk. Mutable edits instead borrow
    // their private staged metadata, never publishing those references to readers.
    struct MappingScratch {
        struct Window {
            uint64_t offset = UINT64_MAX;
            uint8_t data[256];
        } windows[4];

        unsigned next = 0;
        uint64_t first = 0, end = 0; ///< Validated indirect leaf, or an absent subtree.
        uint32_t leaf = 0, ancestors[3]{};
        unsigned ancestors_used = 0;
    };

    long (*metadata_)(void*, uint32_t block, const uint8_t*&) = nullptr;
    void* metadata_context_ = nullptr;
    long metadata(uint64_t offset, void*, size_t, MappingScratch*) const;
    long allocated(uint32_t block, MappingScratch* = nullptr) const;
    long map(const Inode&, uint64_t logical, uint32_t& physical, MappingScratch* = nullptr) const;
    long resize_layout();
    void invalidate_indexes();
    void invalidate_directory(uint32_t inode);
    long index_cursor(const Inode&, htree::Cursor&) const;
    long validate_index(const Inode&, htree::Cursor&) const;
    long indexed_lookup(const Inode&, const char*, DirectoryMatch&) const;
    long attributes(uint32_t block, Inode&, bool& defaults) const;
};
}
