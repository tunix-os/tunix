// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/ext2.hpp>
#include <kernel/ext4_journal.hpp>
#include <tunix/file_range.h>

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
    // Bound the private work of one publication, independent of file size.
    // Long writes and reclamation make progress through successive edits.
    static constexpr unsigned capacity = 64;
    static constexpr unsigned index_mask = 2 * capacity - 1;
    static_assert((capacity & (capacity - 1)) == 0 && capacity <= UINT8_MAX);

    struct Page {
        uint64_t block;
        uint64_t logical; ///< Regular-file block index, UINT64_MAX for metadata.
        bool dirty;
        bool fresh; ///< Newly allocated block; legacy synchronous mode persists it before links.
        uint64_t descriptor_seen[4096 / 32 / 64]; ///< Records sampled under their group leases.
        const uint8_t* borrowed; ///< Immutable whole-page input until this edit finishes.
        uint8_t* data; ///< Points into this edit's block storage, unless bytes() borrows input.

        const uint8_t* bytes() const {
            return borrowed ? borrowed : data;
        }

        // The densest packing is 128 classic 32-byte descriptors per 4 KiB.
        // Sampling a record never entitles the editor to replace that record.
        uint64_t edited[4096 / 32 / 64];

        bool owns(unsigned record) const {
            return edited[record / 64] & (uint64_t(1) << (record % 64));
        }
    } pages[capacity];

    // Keep descriptor scans dense. Whole-page writes often lend their
    // checked input for the edit and never touch the matching block slot.
    alignas(64) uint8_t storage[capacity][4096];

    /// Complete private canonical-page images, including partial page edges.
    file_pages::WritePage replacements[file_pages::WritePage::batch_pages];
    /// Already validated dirty data blocks, zero means absent. The smallest
    /// supported filesystem block is 1 KiB, even on 512-byte sector media.
    uint64_t replacement_blocks[file_pages::WritePage::batch_pages][file_pages::page_bytes / 1024];
    unsigned replacement_count = 0;    ///< Initialized private replacement images in this edit.
    bool log_data = false;             ///< This edit touches file data with the inode +j override.
    bool replacement_prepared = false; ///< finish_pages is owed, including failed preparation.

    struct HashEntry {
        uint32_t hash;
        uint16_t offset, size;
    };

    HashEntry hash_entries[513];              ///< One full 4-KiB leaf plus its pending insertion.
    uint8_t index_old[4096], index_new[4096]; ///< Split scratch, never kernel-stack arrays.
    uint8_t publish_buffer[4096]; ///< Coalesce sub-page blocks before physical-cache publication.
    Workspace::IndexProofs validated{}; ///< Private proofs never published to the mount.

    struct RetiredRun {
        uint64_t first = 0;
        uint32_t count = 0;
    };

    // Each touched flex requires at least one distinct staged bitmap.
    ext4::Placement::Delta changed[capacity];
    unsigned changed_count = 0;
    RetiredRun retired[capacity]{};
    unsigned retired_blocks = 0; ///< Total blocks, independent of compact run count.
    /// Freed in this edit: cannot be reused before publication finishes.
    unsigned retired_count = 0;
    unsigned used = 0; ///< Initialized pages[] prefix; unused payload is unspecified.

    // References into pages[] are private to one Edit and protected by its group
    // leases. Patches update the same bytes; begin/end discard all references.
    struct MetadataRef {
        uint64_t block = UINT64_MAX;
        const uint8_t* bytes = nullptr;
    } metadata[4];

    unsigned metadata_next = 0;
    uint8_t
        page_index[index_mask + 1]{}; ///< Open-addressed block -> staged slot+1; reset per edit.
    // Attribute reconstruction stays off the small kernel stack.
    uint8_t attribute_old[4096], attribute_new[4096];
    // One extent leaf plus the two extra entries from splitting an unwritten run.
    uint8_t extent_entries[4096 + 24];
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

    long open(Writer, Workspace&, MutationWorkspace&, Format = Format::ext2,
              ext4::JournalOptions = {});

    /// Committed and buffered state, never the current private edit. Cache domain held.
    long read_live(uint64_t, void*, size_t) const;

    bool fast_enabled() const {
        return journal_.fast_enabled();
    }

    ext4::Journal::Stats journal_stats() const {
        return journal_.stats();
    }

    /** Called under exclusive cache admission. A data-journal writeback
     * batch needs durable logging and readable home data before retirement.
     * Periodic work also writes all metadata home and reclaims log space. */
    long checkpoint(bool data_batch = false);
    /** Touch the timestamps of a mapped, initialized file after a pure
     * overwrite. Caller holds exclusive inode and domain admission. EAGAIN
     * leaves the inode untouched and requests full mutation preparation. */
    long overwrite(Inode&, Timestamp);
    /// Under domain admission, snapshot filesystem-aligned file bytes
    /// into the journal. Zero the suffix after valid bytes (the EOF block).
    long journal_data(uint64_t offset, const void*, size_t bytes, size_t valid);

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
        /// Short exclusive cache gate for journal publication only. Staging remains parallel.
        void (*lock_domain)(void*) = nullptr;
        void (*unlock_domain)(void*) = nullptr;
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

    uint64_t blocks() const {
        return volume_.blocks_;
    }

    uint32_t inodes() const {
        return volume_.inodes_;
    }

    /// Published edit generation. The calling file pins the writable mount.
    uint64_t dirty_epoch() const;
    /** True if a journaled mount already synced the requested generation.
     * Newer edits cannot invalidate an earlier durability promise. The caller
     * must still observe delayed errors from the backing device. */
    bool synced(uint64_t through) const;
    long sync();
    long close();

    const Volume& volume() const {
        return volume_;
    }

    /** Byte budget of 16 filesystem blocks (up to 17 touched when unaligned).
     * Writer::defer_metadata permits buffered growth; otherwise growth is durable.
     * Pure overwrites may defer with Writer::defer_data
     * and without synchronous=true. reservation_blocks selects advisory placement
     * windows in blocks, bounded by the group geometry. Zero disables the hint.
     * A window grants no capacity.
     * Failed staging publishes no data/allocation; privilege removal may already
     * have updated the inode in its separate security transaction. */
    long write(Inode&, uint64_t, const void*, size_t, Timestamp now, bool reserved = false,
               bool synchronous = false, unsigned reservation_blocks = 64);
    /** Reserve missing blocks, optionally zero or punch an ext4 range. The
     * caller retires intersecting cache pages before layout removal. Mode
     * zero preserves existing bytes. Like write(), E2BIG requests a shorter
     * transaction. Returns the accepted byte count or a negative errno. */
    long reserve(Inode&, uint64_t offset, size_t bytes, Timestamp now, unsigned reservation_blocks,
                 unsigned mode = 0);
    long truncate(Inode&, uint64_t, Timestamp now, unsigned reclaim_blocks = 4096,
                  bool resident_boundary = false);
    /// A nonempty vacancy in create/rename must belong to this exact name
    /// and directory under unchanged namespace admission. Otherwise omit it.
    long create(Inode& parent, const char*, uint16_t mode, uint32_t uid, uint32_t gid,
                Timestamp now, Inode& output, const char* target = nullptr, unsigned umask = 0,
                Volume::Vacancy vacancy = {});
    long link(Inode& parent, const char*, Inode& target, Timestamp now);
    /** Remove a link. Only the exclusive final owner may supply retired:
     * true on return means the same transaction also freed the record.
     * Otherwise the owner still owes drop() after the last reference. */
    long unlink(Inode& parent, const char*, Inode& target, bool directory, Timestamp now,
                bool* retired = nullptr);
    long rename(Inode& from, const char*, Inode& to, const char*, Inode& source, Inode& replaced,
                Timestamp now, Volume::Vacancy vacancy = {});
    // Final inode owner only, after unlink and all live paths/FDs/images retire.
    long drop(Inode&, Timestamp now, unsigned reclaim_blocks = 4096);
    long acl(Inode&, bool defaults, const security::PosixAcl&, Timestamp now);
    /// SET or REMOVE user.* under namespace edit admission. Replace the
    /// inode and its extended block together, including shared-block COW.
    long user_attribute(Inode&, const vfs::UserAttribute&, Timestamp now);
    /// Replace the supported user flags under exclusive mount admission.
    /// Authority and live-writer exclusion are checked by the VFS adapter.
    long file_flags(Inode&, uint32_t flags, Timestamp now);
    /// Set chown for an explicit ownership operation, including a request
    /// which reaffirms existing IDs. It revokes imported file privileges.
    long metadata(Inode&, uint16_t mode, uint32_t uid, uint32_t gid, Timestamp atime,
                  Timestamp mtime, Timestamp now, bool chown = false);

private:
    class Edit;
    Diagnostics diagnostics_{};
    Mutator* parent_ = nullptr;
    Concurrency concurrent_{};
    int block_delta_ = 0, inode_delta_ = 0;
    bool reserved_allocation_ = false;
    uint32_t orphans_ = 0; ///< File slots and overflow chain entries still awaiting final release.
    int orphan_delta_ = 0; ///< One namespace edit adds or removes at most one orphan.
    uint64_t orphan_slot_ = UINT64_MAX; ///< Unpublished update, discarded on rollback.
    long admission(uint64_t offset, size_t bytes) const;
    unsigned shared_record(uint64_t block) const;
    long failure() const;
    void mark_pending();
    void cleaned(uint64_t);
    bool pending() const;
    Diagnostics& counters();
    ext4::Journal journal_;
    Volume volume_;
    Writer writer_{};
    uint64_t (*wall_seconds_)() = nullptr; ///< Optional realtime source for mount bookkeeping.
    MutationWorkspace* work_ = nullptr;
    long failure_ = 0;
    bool mounted_ = false, active_ = false;
    uint64_t dirty_epoch_ = 0, clean_epoch_ = 0;
    uint64_t sampled_epoch_ = 0; ///< Before any packed-record samples in this private edit.
    uint32_t allocation_group_ = 0, allocation_preferred_ = UINT32_MAX;
    long read(uint64_t, void*, size_t) const;
    long stage(uint64_t, uint8_t*&, bool dirty = false, bool initialize = false,
               bool replace = false);
    MutationWorkspace::Page& add_stage(uint64_t block, bool dirty, bool fresh);
    long patch(uint64_t, const void*, size_t);
    long prepare_file(const Inode&, uint64_t boundary_page = UINT64_MAX);
    long edit_file(Inode&, uint64_t offset, const void*, size_t, Timestamp now, bool reserved,
                   bool synchronous, unsigned reservation_blocks, unsigned mode = 0);
    long commit(bool durable = true, bool synchronous = false, const Inode* file = nullptr);
    long journal_commit(bool synchronous, const Inode*);
    long commit_home(bool durable, bool synchronous);
    void publish_placement();
    long rebase_metadata();
    ext4::Journal::FileEdit file_change(const Inode*) const;
    long fail(long);
    long counts(uint32_t group, int blocks, int inodes, int directories = 0);
    long orphan(Inode&, bool add);
    long orphan_chain(uint32_t number, bool add);
    long mount_state(bool clean);
    long prepare_bitmap(uint32_t group, bool inode, uint8_t*& bits);
    long seal_metadata();
    long directory_patch(const Inode&, uint64_t block, unsigned base, unsigned offset, const void*,
                         unsigned bytes);
    struct ExtentPath;
    long extent_path(Inode&, uint32_t logical, ExtentPath&);
    enum class ExtentEdit { initialize, reserve, punch, zero };
    long extent_edit(Inode&, uint32_t logical, uint64_t physical, unsigned length, bool reserved,
                     ExtentEdit = ExtentEdit::initialize);
    long extent_clear(Inode&, uint64_t offset, uint64_t end, bool punch, unsigned window);
    long extent_reserve(Inode&, uint64_t first, uint64_t end, unsigned window);
    long extent_trim(Inode&, uint64_t keep, bool& again, unsigned budget);
    long free_run(uint64_t first, unsigned count);
    long allocate_block(uint32_t group, uint64_t&, bool reserved);
    // Full replacements borrow initialized bytes until commit. Unwritten
    // extents own disk blocks but must never publish their prior contents.
    enum class Fill { zero, replace, unwritten };
    long allocate_run(uint32_t group, uint64_t& first, unsigned& count, bool reserved,
                      Inode* owner = nullptr, unsigned window = 0, Fill = Fill::zero);
    int staged(uint64_t block) const; ///< Bounded scratch lookup, no transport access.
    long free_block(uint64_t);
    long store(Inode&);
    long allocate_inode(const Inode& parent, const char* name, unsigned length, Inode&);
    enum class NameState { check, absent };
    long add_entry(Inode&, const char*, const Inode&, NameState = NameState::check,
                   Volume::Vacancy = {});
    long indexed_add(Inode&, const char*, unsigned length, const Inode&, NameState);
    long convert_index(Inode&);
    long index_insert(Inode&, htree::Cursor&, uint32_t hash, uint32_t block);
    long append_directory(Inode&, uint32_t& logical, uint64_t& physical);
    long change_subdirectories(Inode&, bool add);
    long remove_entry(Inode&, const Volume::DirectoryMatch&);
    long resolve_entry(const Inode&, const char*, Volume::DirectoryMatch&, Inode&);
    long directory_empty(const Inode&) const;
    long release_inode(const Inode&, Timestamp);
    long release_attribute(uint64_t);

    struct AttributeEdit {
        const vfs::UserAttribute* user = nullptr; ///< One name in the user namespace.
        bool acl = false;             ///< Repack access and default ACLs after a mode/ACL edit.
        bool drop_capability = false; ///< Strip Linux file capabilities on data/owner changes.
    };

    long store_attributes(Inode&, AttributeEdit);
    long strip_privileges(Inode&, Timestamp now);
    long ensure(Inode&, uint64_t logical, uint64_t&, bool reserved, uint64_t supplied = 0);
    long trim(Inode&, uint32_t&, unsigned depth, uint64_t base, uint64_t keep, bool& changed,
              unsigned budget, uint64_t& cursor);
};
}
