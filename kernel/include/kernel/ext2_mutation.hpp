#pragma once
#include <kernel/ext2.hpp>

namespace kernel::ext2 {
// The caller owns a writable media epoch and either serializes this Mutator or
// creates operation-local sessions with explicit inode/group admission.
// write updates the coherent byte store; sync is its durability barrier. Once a
// write fails, poison must retain admission/backing and prohibit further use.
using Writer = partition::Writer;

/** Private scratch for one admitted Mutator session. Borrowers may reuse the
 * allocation without clearing its payload: Edit resets counts/proof indexes,
 * and each staging path initializes the bytes it exposes. Only used prefixes
 * are valid; stale payload and metadata references never cross edit boundaries.
 * Keep this large workspace off the kernel stack and retain it through finish.
 * @see @ref md_docs_2ext2 "Ext2 publication and metadata reuse"
 */
struct MutationWorkspace {
    static constexpr unsigned capacity = 64;

    struct Page {
        uint32_t block;
        uint64_t logical; ///< Regular-file block index, UINT64_MAX for metadata.
        bool dirty;
        bool fresh; ///< Newly allocated block; legacy synchronous mode persists it before links.
        uint8_t data[4096];
        /// Private baseline; packed metadata publishes whole changed records.
        uint8_t original[4096];
    } pages[capacity];

    file_pages::WritePage replacements[18]; ///< Complete private canonical-page images.
    uint32_t replacement_blocks[18][4]; ///< Already validated dirty data blocks, zero means absent.
    unsigned replacement_count = 0;     ///< Initialized private replacement images in this edit.
    bool replacement_prepared = false;  ///< finish_pages is owed, including failed preparation.

    struct HashEntry {
        uint32_t hash;
        uint16_t offset, size;
    };

    HashEntry hash_entries[513];              ///< One full 4-KiB leaf plus its pending insertion.
    uint8_t index_old[4096], index_new[4096]; ///< Split scratch, never kernel-stack arrays.
    uint8_t publish_buffer[4096]; ///< Coalesce sub-page blocks before physical-cache publication.
    uint64_t validated[64]{};     ///< Transaction-local proofs; never published to the mount.

    struct RetiredRun {
        uint32_t first = 0, count = 0;
    };

    RetiredRun retired[64]{};
    unsigned retired_blocks = 0; ///< Total blocks, independent of compact run count.
    /// Freed in this edit: cannot be reused before publication finishes.
    unsigned retired_count = 0;
    unsigned used = 0; ///< Initialized pages[] prefix; unused payload is unspecified.

    // References into pages[] are private to one Edit and protected by its group
    // leases. Patches update the same bytes; begin/end discard all references.
    struct MetadataRef {
        uint32_t block = UINT32_MAX;
        const uint8_t* bytes = nullptr;
    } metadata[4];

    unsigned metadata_next = 0;
    uint8_t page_index[128]{}; ///< Open-addressed block -> staged slot+1; reset per edit.
    uint64_t descriptor_seen[(group_limit + 63) / 64]; ///< Records sampled under their group lease.
    // Attribute reconstruction stays off the small kernel stack.
    uint8_t attribute_old[4096], attribute_new[4096];
};

/** Bounded prepared metadata edits under caller-owned inode/group admission.
 * Pre-publication errors discard staging; publication errors retain a failed
 * filesystem because already visible bytes cannot be rolled back safely.
 * An unclean marker is durable before any edits; clean close follows final sync.
 * Ordinary buffered edits publish coherently without an implicit device fence.
 * @see @ref md_docs_2filesystem-sync "Buffered I/O and synchronization semantics"
 */
class Mutator {
public:
    struct Diagnostics {
        uint64_t allocation_groups = 0, allocation_bits = 0, committed_pages = 0, fences = 0;
    };

    /// Mount-wide atomic samples; individual counters need not share an instant.
    Diagnostics diagnostics() const {
        const auto& counters = parent_ ? parent_->diagnostics_ : diagnostics_;
        return {__atomic_load_n(&counters.allocation_groups, __ATOMIC_RELAXED),
                __atomic_load_n(&counters.allocation_bits, __ATOMIC_RELAXED),
                __atomic_load_n(&counters.committed_pages, __ATOMIC_RELAXED),
                __atomic_load_n(&counters.fences, __ATOMIC_RELAXED)};
    }

    long open(Writer, Workspace&, MutationWorkspace&);

    /** An operation owns its scratch and group leases until its final publication.
     * group() acquires ascending group IDs or requests a restart before accessing
     * a lower unheld group. Accounting reserves global deltas before publication;
     * publish_counts() merges the latest reserved totals, never a stale snapshot.
     * No callback may expose staged bytes on a failed preparation. */
    struct Concurrency {
        void* context = nullptr;
        long (*group)(void*, unsigned) = nullptr;
        long (*reserve_counts)(void*, int blocks, int inodes, bool reserved) = nullptr;
        long (*publish_counts)(void*) = nullptr;
    };

    /** Initialize borrowed operation state; the parent and scratch must outlive it.
     * The caller holds the target inode admission before acquiring group leases.
     * Mount sync/close and structural changes require exclusive lifecycle admission;
     * an operation does not independently own or close the mount. */
    long session(Mutator& destination, Writer, MutationWorkspace&, Concurrency);

    unsigned groups() const {
        return volume_.group_count_;
    }

    unsigned inode_group(uint32_t inode) const {
        return (inode - 1) / volume_.inodes_per_group_;
    }

    uint32_t blocks() const {
        return volume_.blocks_;
    }

    uint32_t inodes() const {
        return volume_.inodes_;
    }

    long sync();
    long close();

    const Volume& volume() const {
        return volume_;
    }

    /** Byte budget of 16 filesystem blocks (up to 17 touched when unaligned).
     * Writer::defer_metadata permits buffered growth; otherwise growth is durable.
     * Pure overwrites may defer with Writer::defer_data
     * and without synchronous=true. reservation_blocks selects advisory placement
     * windows, 0 disables data hints and 256 is the maximum. It grants no capacity.
     * Failed staging publishes no data/allocation; privilege removal may already
     * have updated the inode in its separate security transaction. */
    long write(Inode&, uint64_t, const void*, size_t, uint32_t now, bool reserved = false,
               bool synchronous = false, unsigned reservation_blocks = 64);
    /// Allocate and zero missing blocks for one transaction. Existing bytes survive.
    long reserve(Inode&, uint64_t offset, size_t bytes, uint32_t now, unsigned reservation_blocks);
    long truncate(Inode&, uint64_t, uint32_t now, unsigned reclaim_blocks = 4096,
                  bool resident_boundary = false);
    long create(Inode& parent, const char*, uint16_t mode, uint32_t uid, uint32_t gid, uint32_t now,
                Inode& output, const char* target = nullptr, unsigned umask = 0);
    long link(Inode& parent, const char*, Inode& target, uint32_t now);
    long unlink(Inode& parent, const char*, Inode& target, bool directory, uint32_t now);
    long rename(Inode& from, const char*, Inode& to, const char*, Inode& source, Inode& replaced,
                uint32_t now);
    // Final inode owner only, after unlink and all live paths/FDs/images retire.
    long drop(Inode&, uint32_t now, unsigned reclaim_blocks = 4096);
    long acl(Inode&, bool defaults, const security::PosixAcl&, uint32_t now);
    long metadata(Inode&, uint16_t mode, uint32_t uid, uint32_t gid, uint32_t atime, uint32_t mtime,
                  uint32_t now);

private:
    class Edit;
    Diagnostics diagnostics_{};
    Mutator* parent_ = nullptr;
    Concurrency concurrent_{};
    int block_delta_ = 0, inode_delta_ = 0;
    bool reserved_allocation_ = false;
    long admission(uint64_t offset, size_t bytes) const;
    unsigned shared_record(uint32_t block) const;
    long failure() const;
    void mark_pending();
    void cleaned(uint64_t);
    uint64_t dirty_epoch() const;
    bool pending() const;
    Diagnostics& counters();
    Volume volume_;
    Writer writer_{};
    MutationWorkspace* work_ = nullptr;
    long failure_ = 0;
    bool mounted_ = false, active_ = false;
    uint64_t dirty_epoch_ = 0, clean_epoch_ = 0;
    uint32_t allocation_group_ = 0, allocation_preferred_ = UINT32_MAX;
    uint32_t allocation_hint_[group_limit]{}; // Advisory only; bitmap always revalidated.
    long read(uint64_t, void*, size_t) const;
    long stage(uint32_t, uint8_t*&, bool dirty = false, bool initialize = false,
               bool replace = false);
    long patch(uint64_t, const void*, size_t);
    long prepare_file(const Inode&, uint64_t boundary_page = UINT64_MAX);
    long edit_file(Inode&, uint64_t offset, const void*, size_t, uint32_t now, bool reserved,
                   bool synchronous, unsigned reservation_blocks);
    long commit(bool durable = true, bool synchronous = false);
    long fail(long);
    long counts(uint32_t group, int blocks, int inodes, int directories = 0);
    long allocate_block(uint32_t group, uint32_t&, bool reserved);
    /// clear=false requires full replacement of every allocated block before
    /// commit. Failed preparation discards all private bytes and allocation edits.
    long allocate_run(uint32_t group, uint32_t& first, unsigned& count, bool reserved,
                      uint32_t owner = 0, unsigned window = 0, bool clear = true);
    int staged(uint32_t block) const; ///< Bounded scratch lookup, no transport access.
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
    long ensure(Inode&, uint64_t logical, uint32_t&, bool reserved, uint32_t supplied = 0);
    long trim(Inode&, uint32_t&, unsigned depth, uint64_t base, uint64_t keep, bool& changed,
              unsigned budget, uint64_t& cursor);
};
}
