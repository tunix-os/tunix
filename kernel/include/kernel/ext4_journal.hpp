// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/ext4.hpp>
#include <kernel/partition.hpp>
#include <tunix/mount.h>

namespace kernel::block {
struct WriteSpan;
}

namespace kernel::ext4 {

/// Mount policy and storage operations that bypass logical file writeback.
/// All callbacks run in thread context under the filesystem's exclusive cache gate.
struct JournalOptions {
    DataMode data = DataMode::inherit;
    bool require_journal = false; ///< Refuse journal-specific options on unjournaled media.
    bool require_fast = false;    ///< An explicit request must not be silently downgraded.
    bool fast = true;             ///< Use the on-disk fast-commit area if eligible.
    unsigned commit_seconds = 0;  ///< Zero selects the disk or system default.

    static DataMode mode(unsigned flags) {
        switch (flags & TU_MOUNT_DATA_MASK) {
        case TU_MOUNT_DATA_ORDERED:
            return DataMode::ordered;
        case TU_MOUNT_DATA_WRITEBACK:
            return DataMode::writeback;
        case TU_MOUNT_DATA_JOURNAL:
            return DataMode::journal;
        default:
            return DataMode::inherit;
        }
    }

    /// Apply on-disk defaults only to fields the mount did not supply.
    /// The fast log cannot carry the file bytes required by data=journal.
    void resolve(unsigned defaults) {
        if (data == DataMode::inherit)
            data = mode(defaults) == DataMode::inherit ? DataMode::ordered : mode(defaults);
        if (!commit_seconds)
            commit_seconds = defaults >> TU_MOUNT_COMMIT_SHIFT;
        if (!commit_seconds)
            commit_seconds = TU_MOUNT_COMMIT_DEFAULT;
        if (data == DataMode::journal || (!require_fast && (defaults & TU_MOUNT_NOFAST_COMMIT)))
            fast = false;
    }

    unsigned credits = 0; ///< Memory budget in filesystem blocks. Zero uses the journal limit.
    /// Ordered dependency flush excludes data already routed to JBD2.
    /// A data-log callback may itself need to commit to free credits.
    long (*order_data)(void*) = nullptr;
    bool (*pending_data)(void*) = nullptr; ///< Check the domain's data-log queue.
    /// Buffer log and home metadata in the physical cache, with forward
    /// progress independent of dirty file data. Defaults to Writer::write.
    long (*stage_metadata)(void*, uint64_t offset, const void*, size_t bytes) = nullptr;
    long (*media_sync)(void*) = nullptr; ///< Drain physical writes without entering file writeback.
    /// Submit immutable file data or isolated journal blocks, relative to the partition.
    /// May consume the span vector. Return only after all I/O has retired.
    long (*write_ranges)(void*, block::WriteSpan*, unsigned) = nullptr;
    /// Optional durable write of one isolated marker after the preflush.
    /// ENOTSUP guarantees no submission. All other failures poison the mount.
    long (*seal)(void*, uint64_t offset, const uint8_t*, unsigned bytes) = nullptr;
    bool aligned_log = false; ///< Partition starts on a cache-page boundary.
    uint64_t (*wall_seconds)() = nullptr;
    void (*schedule)(void*, unsigned seconds) = nullptr;
};

/** Internal JBD2 log. One running transaction coalesces block after-images.
 * Consecutive durable transactions share a later home checkpoint. A shadow
 * per home block retains only the latest version until tail advancement.
 * Private metadata never enters the physical writeback queue before commit.
 * The owner serializes publication and sync, and poisons the mount on I/O failure.
 * Uses Linux's v3 checksums, 64-bit tags and optional ext4 fast-commit records.
 */
class Journal {
public:
    Journal() = default;
    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;
    ~Journal();

    struct Stats {
        uint64_t commits = 0, fast = 0, logged_blocks = 0, checkpoints = 0;
    };

    Stats stats() const {
        return stats_;
    }

    bool active() const {
        return map_ != nullptr;
    }

    bool journals_data() const {
        return options_.data == DataMode::journal;
    }

    bool pending_data() const {
        return options_.pending_data && options_.pending_data(writer_.context);
    }

    long failure() const {
        return failure_;
    }

    bool pending() const {
        return used_ != 0;
    }

    bool fast_enabled() const {
        return fast_ != nullptr;
    }

    /// Admit only an idle internal journal. The caller must retain map until close.
    long open(partition::Writer, const Zones& map, unsigned bytes, unsigned blocks,
              const uint8_t* uuid, bool has_fast, JournalOptions);
    /// Publish the log tail only after needs_recovery has reached stable storage.
    long start();
    /// Return a borrowed after-image valid until publication or checkpoint.
    const uint8_t* image(uint64_t block) const;
    /// True if a direct data write could clobber an older, still recoverable owner.
    bool reused(uint64_t bitmap, unsigned bit, uint64_t block) const;
    /// Reserve before publication. May checkpoint to return credits. No partial publication.
    long reserve(unsigned credits, bool fast_candidate = false);

    bool ready(unsigned credits) const {
        return credits <= limit_ - used_ - fc_pages_ && credits <= available_;
    }

    /// Infallible once the caller has reserved one credit per new block.
    /// The suffix beyond valid bytes is zeroed in the owned log image.
    void put(uint64_t block, const uint8_t* bytes, bool data, unsigned valid = UINT32_MAX);
    /// Update an already enrolled inode record under the exclusive domain.
    /// Refuse a new block, a data image or a pending full-to-fast transition.
    /// False requests ordinary reserving preparation. No allocation, IO or commit here.
    bool replace_inode(uint64_t block, unsigned within, uint32_t ino, const uint8_t*, unsigned);
    /// Quarantine a freed interval until checkpoint. False requests immediate checkpoint.
    bool retire(uint64_t bitmap, unsigned bit, unsigned blocks);

    /// Candidate for fast commit. The staged inode belongs to the current edit
    /// until track() copies it. A null record selects the complete transaction.
    struct FileEdit {
        uint32_t ino = 0;
        const uint8_t* raw = nullptr;
        unsigned bytes = 0;
        uint32_t logical = 0;
        uint64_t physical = 0;
        unsigned count = 0;

        /// Append one initialized filesystem block. Holes and new metadata
        /// cannot be represented by a single ADD_RANGE.
        void extend(uint64_t file_block, uint64_t disk_block);
        /// Return the supported raw INODE length, or zero for physical logging.
        unsigned replay_bytes() const;
    };

    /// Report the file edit or force the next sync to log the whole transaction.
    void track(FileEdit);
    /// Synchronize file data and log once, including an mmap-only edit.
    long sync();
    /** Make pending edits recoverable. Explicit sync may leave stable
     * transactions in the log. Reuse, periodic work and close additionally
     * checkpoint every home image and advance the durable tail. */
    long commit(bool sync_only = false);
    /// Flush the log and mark it empty before clearing the filesystem recovery bit.
    long close();

private:
    // Hash by home block and append in first-dirtied order. The payload is a
    // separate allocation so a 4-KiB image never needs a second backing frame.
    struct Buffer {
        uint64_t block;
        bool data, escaped, queued;
        uint8_t *bytes, *retired;
        Buffer *next, *collision, *dirty_next;
    };

    Buffer** buckets_ = nullptr;
    Buffer *first_ = nullptr, *last_ = nullptr, *spare_ = nullptr;
    Buffer *dirty_head_ = nullptr, *dirty_tail_ = nullptr;
    unsigned dirty_ = 0; ///< Images modified since the last full transaction.
    unsigned held_ = 0;  ///< Circular log blocks since the last tail advance.
    size_t slots_ = 0;
    unsigned used_ = 0, available_ = 0, limit_ = 0;
    partition::Writer writer_{};
    JournalOptions options_{};
    const Zones* map_ = nullptr;
    unsigned size_ = 0, start_ = 0, end_ = 0, head_ = 0;
    uint32_t sequence_ = 0, seed_ = 0;
    uint8_t *super_ = nullptr, *scratch_ = nullptr, *fast_ = nullptr;
    block::WriteSpan* batch_ = nullptr; ///< One descriptor + payload, allocated before publication.
    unsigned fc_first_ = 0, fc_end_ = 0, fc_next_ = 0, fc_used_ = 0;
    unsigned fc_zero_end_ = 0; ///< [fc_next_, fc_zero_end_) is zero after each seal.
    Buffer *fc_head_ = nullptr, *fc_tail_ = nullptr; ///< Complete PAD-terminated prefix blocks.
    unsigned fc_pages_ = 0; ///< Prefix only. The last block is always in fast_.
    uint32_t fc_crc_ = 0;
    uint32_t fc_inode_ = 0;  ///< Last INODE TLV, coalesced only before the next range or tail.
    unsigned fc_offset_ = 0; ///< Raw bytes of the final unsealed INODE value.
    unsigned fc_range_ = 0;  ///< Its last ADD_RANGE value, zero when absent.
    bool eligible_ = false, changed_ = false;
    bool contains_data_ = false; ///< Running transaction has at least one file payload.
    long failure_ = 0;           ///< First log I/O failure. Never recycle an uncertain transaction.
    Stats stats_{};
    Buffer* find(uint64_t) const;
    long prepare(unsigned);
    void dirty(Buffer&);
    void clear();
    uint64_t offset(unsigned) const;
    long write_log(unsigned, const uint8_t*);
    long clear_fast(unsigned first, unsigned stop);
    long guard_fast(unsigned next);
    long fence();

    long order_data() {
        return (options_.order_data ? options_.order_data : writer_.sync)(writer_.context);
    }

    long seal(unsigned logical, const uint8_t*);
    long update_super(bool clean, bool suspend_fast = false);
    void record(bool fast, unsigned blocks);
    long log_full();
    long write_data();
    long checkpoint();
    unsigned maximum_log_blocks() const;
    void choose_start();
    bool room_for_next() const;

    bool needs_fast_base() const {
        return fast_ && held_ && !dirty_;
    }

    // Even an already-published resident overwrite can append tags. Never
    // allocate with those page locks held. Borrow optional journal credits.
    bool pad_fast();
    void recycle_fast();

    bool can_fast() const {
        return eligible_ && fc_used_ && fc_pages_ <= dirty_;
    }

    long log_fast();
};
}
