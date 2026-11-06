#pragma once
#include <kernel/ext2.hpp>

namespace kernel::ext2 {
// The caller owns an exclusive writable media epoch and serializes mutations.
// write updates the coherent byte store; sync is its durability barrier. Once a
// write fails, poison must retain admission/backing and prohibit further use.
using Writer = partition::Writer;

struct MutationWorkspace {
    static constexpr unsigned capacity = 64;

    struct Page {
        uint32_t block;
        bool dirty;
        bool fresh; ///< Unreachable newly allocated block: persist before metadata publication.
        uint8_t data[4096];
    } pages[capacity];

    struct HashEntry {
        uint32_t hash;
        uint16_t offset, size;
    };

    HashEntry hash_entries[513];              ///< One full 4-KiB leaf plus its pending insertion.
    uint8_t index_old[4096], index_new[4096]; ///< Split scratch, never kernel-stack arrays.
    uint32_t retired[64]{};
    unsigned retired_count = 0; ///< Freed in this edit: cannot be reused before its fence.
    unsigned used = 0;
    // Attribute reconstruction stays off the small kernel stack.
    uint8_t attribute_old[4096], attribute_new[4096];
};

// Bounded prepared metadata edits. Pre-publication errors discard staging;
// publication errors retain a failed filesystem, rather than inventing rollback.
// An unclean marker is durable before any edits; clean close follows final sync.
class Mutator {
public:
    struct Diagnostics {
        uint64_t allocation_groups = 0, allocation_bits = 0, committed_pages = 0, fences = 0;
    };

    /// Serialized by the same filesystem I/O guard as mutations; no reset.
    Diagnostics diagnostics() const {
        return diagnostics_;
    }

    long open(Writer, Workspace&, MutationWorkspace&);
    long sync();
    long close();

    const Volume& volume() const {
        return volume_;
    }

    /// At most 16 filesystem blocks per edit. Growth is durable; pure overwrites
    /// may defer only with Writer::defer_data and without synchronous=true.
    /// Privilege removal may update the inode even if subsequent staging fails.
    long write(Inode&, uint64_t, const void*, size_t, uint32_t now, bool reserved = false,
               bool synchronous = false);
    long truncate(Inode&, uint64_t, uint32_t now);
    long create(Inode& parent, const char*, uint16_t mode, uint32_t uid, uint32_t gid, uint32_t now,
                Inode& output, const char* target = nullptr, unsigned umask = 0);
    long link(Inode& parent, const char*, Inode& target, uint32_t now);
    long unlink(Inode& parent, const char*, Inode& target, bool directory, uint32_t now);
    long rename(Inode& from, const char*, Inode& to, const char*, Inode& source, Inode& replaced,
                uint32_t now);
    // Final inode owner only, after unlink and all live paths/FDs/images retire.
    long drop(Inode&, uint32_t now);
    long acl(Inode&, bool defaults, const security::PosixAcl&, uint32_t now);
    long metadata(Inode&, uint16_t mode, uint32_t uid, uint32_t gid, uint32_t atime, uint32_t mtime,
                  uint32_t now);

private:
    class Edit;
    Diagnostics diagnostics_{};
    Volume volume_;
    Writer writer_{};
    MutationWorkspace* work_ = nullptr;
    long failure_ = 0;
    bool mounted_ = false, active_ = false, pending_data_ = false;
    uint32_t allocation_group_ = 0, allocation_preferred_ = UINT32_MAX;
    uint32_t allocation_hint_[group_limit]{}; // Advisory only; bitmap always revalidated.
    long read(uint64_t, void*, size_t) const;
    long stage(uint32_t, uint8_t*&, bool dirty = false, bool initialize = false);
    long patch(uint64_t, const void*, size_t);
    long commit(bool durable = true);
    long fail(long);
    long counts(uint32_t group, int blocks, int inodes, int directories = 0);
    long allocate_block(uint32_t group, uint32_t&, bool reserved);
    long free_block(uint32_t);
    long store(const Inode&);
    long allocate_inode(const Inode& parent, Inode&);
    long add_entry(Inode&, const char*, const Inode&);
    long indexed_add(Inode&, const char*, const Inode&);
    long convert_index(Inode&);
    long index_insert(Inode&, htree::Cursor&, uint32_t hash, uint32_t block);
    long append_directory(Inode&, uint32_t& logical, uint32_t& physical);
    long remove_entry(const Inode&, const char*, uint32_t expected);
    long entry_offset(const Inode&, const char*, uint64_t&);
    long directory_empty(const Inode&) const;
    long release_attribute(uint32_t);
    long store_acls(Inode&);
    long ensure(Inode&, uint64_t logical, uint32_t&, bool reserved);
    long trim(Inode&, uint32_t&, unsigned depth, uint64_t base, uint64_t keep, bool& changed);
};
}
