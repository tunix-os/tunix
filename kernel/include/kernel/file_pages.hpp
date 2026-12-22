// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/file_cache.hpp>
#include <kernel/file_layout.hpp>
#include <kernel/page_index.hpp>
#include <kernel/block_device.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::vfs {
struct File;
struct Node;
enum class SyncIntent;
}

namespace kernel::user {
struct Region;
struct Space;
}

namespace kernel::partition {
class WritableView;
class ReadOnlyView;
}

namespace kernel::file_pages {
struct Source;
struct Resident;
struct ResidentSlab;

/** Optional scalar destination for an entire resident read window. Once a
 * prefix has gone to private scratch, finish there to preserve fault/short
 * read semantics. Set delivered only after publishing the whole window. */
struct DirectRead {
    vfs::Transfer& target;
    size_t position;
    bool delivered = false;
};
struct ReadAhead;
struct WriteBehind;
struct WriteFlight;

/** Pinned writeback selected under domain admission. A caller holding the
 * inode exclusively through submission can defer the copy and device submit
 * past domain release. Never wait for the domain while holding a dispatch. */
class WriteDispatch {
public:
    WriteDispatch() = default;
    WriteDispatch(const WriteDispatch&) = delete;
    WriteDispatch& operator=(const WriteDispatch&) = delete;
    ~WriteDispatch();
    /// Submit prepared flights in thread context. Collection reports failures.
    void submit();

private:
    friend struct Source;
    WriteFlight* first_ = nullptr;
    WriteFlight* last_ = nullptr;
};

enum class WritePolicy {
    byte_edit,       ///< Backend needs existing page contents.
    replace_pages,   ///< Complete-page replacements can skip old fills.
    replace_in_place ///< Layout and bytes publish together without replacing the frame.
};

/** Per-filesystem coherence boundary. Independent ext2 publications share the
 * gate; alias changes, fills, writeback and VM retirement require exclusivity.
 * Filesystem lifecycle/inode/group leases precede this gate. User copies never
 * retain it. Legacy backends retain exclusive operation admission. */
struct Domain {
    /// Shared resident access/publication; exclusive layout and I/O transitions.
    thread::RwLock gate;
    thread::Mutex* mutations = nullptr;
    /// Borrowed writable partition; outlives bound sources.
    partition::WritableView* writer = nullptr;
    const partition::ReadOnlyView* reader = nullptr;
    /// Optional backend transaction barrier for fsync/msync. Must drain
    /// canonical data and metadata. Domain::sync itself does not recurse here.
    void* transaction = nullptr;
    long (*sync_transaction)(void*) = nullptr;
    /// Optional per-source data log. Each aligned slice is borrowed only
    /// during this call. Its offset is relative to the mounted partition.
    /// Valid bytes come first, followed by implicit zeroes through EOF.
    long (*stage_data)(void*, uint64_t offset, const void*, size_t bytes, size_t valid) = nullptr;
    /// Complete even an already captured batch before returning its pages to reclaim.
    long (*commit_data)(void*) = nullptr;
    Source* sources = nullptr;
    Source* writable_sources = nullptr; ///< Only inodes that may have writable shared PTEs.
    Resident* resident = nullptr;
    Resident* oldest = nullptr;
    /// Non-full descriptor slabs. Exclusive gate ownership covers allocation
    /// and retirement. The last release immediately returns the frame.
    ResidentSlab* partial = nullptr;
    /// Buffered structural metadata uses per-inode ranges plus conservative
    /// whole-domain closure for mutations without a complete owner proof.
    bool metadata_dependencies = false;
    bool full_sync_required = true; ///< Unknown/retired dependency owners require closure.
    unsigned indexed = 0;        ///< Cache-index accounting for pressure, including prepared pins.
    unsigned pages = 0;          ///< Published and pending logical residents charged to this mount.
    unsigned pending_writes = 0; ///< Versioned snapshots still charged to dirty residency.
    unsigned pending_reads = 0;  ///< Included in pages; capped to preserve demand headroom.
    cache::DirtySet dirty_sources;  ///< Home writeback only. May merge across inodes.
    cache::DirtySet logged_sources; ///< Excluded from ordered commit dependencies.
    bool prefer_logged = false;     ///< Share pressure assistance between the two queues.
    bool prefer_physical = true;    ///< Alternate inode and physical work when both are dirty.
    unsigned readers = 0;           ///< Current shared domain owners, diagnostic only.
    block::ReadSpan reads[block::read_span_limit]{};   ///< Direct fill plan, exclusive gate held.
    block::WriteSpan writes[block::read_span_limit]{}; ///< Write plan pinned by domain admission.

    /// Half-open physical-page run, merged without spanning unowned gaps.
    struct RetirementRange {
        uint64_t first; ///< First physical cache page.
        uint64_t end;   ///< Exclusive physical cache page limit.
    };

    /// Prepaid scratch under exclusive Domain admission; never on a fault stack.
    RetirementRange retirement[cache::io_pages * 8]{};
    Layout layouts[cache::io_pages]{}; ///< Bounded mapping proofs under exclusive gate.
    struct Alias;
    /// Physical page -> list of disjoint sector owners (at most eight).
    /// The representative's intrusive index node lives with its logical resident.
    cache::PageIndex<Alias> alias_index;
    SpinLock alias_lock;
    /// Cold demand readers coalesce by inode/page; no mount gate spans media I/O.
    thread::Mutex demand_gates[64];
    alignas(16) uint8_t staging[4096]{};
    uint8_t admission[4096]{};
    /// Scratch for one authorized write fault. All pins must be transferred
    /// to mappings or dropped before releasing exclusive domain admission.
    cache::FramePin fault_pins[cache::io_pages];
    cache::WritebackBatch tail_batch; ///< Cross-inode foreground writeback under the gate.
    uint8_t write_batch[cache::write_io_pages *
                        4096]{}; ///< Domain-serialized contiguous writeback staging.
    ~Domain();
    cache::Object* backing() const;
    uint64_t base() const;
    uint64_t length() const; ///< Validated partition extent, in bytes.
    uint64_t epoch() const;
    long raw_read(uint64_t, void*, size_t);
    long raw_write(uint64_t, const void*, size_t);
    void lock();
    void unlock();
    void lock_shared(unsigned& token);
    void unlock_shared(unsigned token);
    void bind(partition::WritableView&, thread::Mutex&);
    void bind(const partition::ReadOnlyView&, thread::Mutex&);
    long sync(); ///< Caller owns gate. Drain both log and home queues.
    /// Flush ordered dependencies during a log commit. Never recurse into
    /// the log or touch its pinned input. Requires exclusive admission.
    long sync_home();
    /** Stage sector-aligned journal or checkpoint bytes, partition-relative.
     * Caller owns the domain exclusively, outside backing publication. May
     * write back prior physical pages. Never enters the logical dirty list
     * or issues a durability fence. Fails on aliases or storage errors. */
    long stage_metadata(uint64_t offset, const void*, size_t bytes);
    cache::WritebackResult writeback(unsigned maximum); ///< Gate held; no persistence fence.
    long reserve(unsigned pages);
    long revoke_writers();
    /** Exclusive domain. Retire a cold run or return a negative errno.
     * Demand may grow capacity, write back or revoke mappings. A nonzero
     * prediction permits only that many clean, unmapped pages and limits
     * the aging walk to a read window per pass. */
    long trim_one(unsigned prediction = 0);
    long route_read(uint64_t offset, void*, size_t);
    long route_write(uint64_t offset, const void*, size_t);
    unsigned owned_mask(uint64_t physical_page);
};

/** Operation-owned canonical replacement reservation. Backend inode admission
 * precedes prepare/finish's exclusive Domain gate. publish uses shared Domain
 * admission and a backing publication credit; it allocates nothing. No content
 * lock survives a callback. Cancelled new pages never mask physical writeback. */
struct WriteBatch {
    static constexpr unsigned capacity = WritePage::batch_pages;
    Source* source = nullptr;         ///< Bound inode; retained by the enclosing operation.
    const WritePage* input = nullptr; ///< Borrowed immutable replacements through finish().
    unsigned used = 0;        ///< Prepared prefix requiring release, including failed preparation.
    Source* append = nullptr; ///< Inode-exclusive, outside the old EOF. No owner claims yet.
    uint64_t first_append = 0;
    unsigned prepaid = 0;
    bool layout_change = false; ///< Relayout publication requires an exclusive Domain gate.

    struct Page {
        Resident* resident = nullptr;
        Resident* replacement = nullptr; ///< Staged alias owner for the same logical page.
        cache::ReplacementPin pin;
        bool created = false;
    } pages[capacity];

    ~WriteBatch(); ///< Requires finish under Domain admission before destruction.
    /** Optionally prefill whole new pages from immutable kernel memory before
     * taking the domain. Caller holds the inode exclusively. A miss simply
     * selects ordinary admission. Call cancel_append before dropping the inode
     * if a failed edit never reached prepare/finish. */
    void prefill_append(Source&, uint64_t offset, const uint8_t* data, size_t bytes);
    void cancel_append();
    /// Reserve/initialize without exposing bytes; finish() is required even on partial failure.
    long prepare(Source&, const WritePage*, unsigned);
    /// Publish without allocation. Hold Domain exclusive if layout_change is set.
    long publish();
    /// Exclusive Domain admission. Release reservations and schedule eligible
    /// snapshots. A supplied dispatch must be submitted before leaving this inode.
    void finish(WriteDispatch* deferred = nullptr);
};

/** Logical file data without physical disk layout. A cold fill may wait for
 * another process and therefore runs with no VM, pager or cache locks held.
 * VM then rechecks EOF and the winning page under gate before installing PTEs.
 * A shared write grant must mark the page dirty before any writable alias. */
struct Pager {
    thread::InodeRwLock gate;
    long (*populate)(vfs::File&, uint64_t page) = nullptr;
    long (*dirty)(vfs::File&, uint64_t page, cache::FramePin&) = nullptr;
};

/** Stable inode incarnation, owned by its node. Final node release retires every
 * cache alias before freeing this object. Mappings separately retain an open
 * description and therefore the original mount/permission policy.
 * @see @ref md_docs_2vm-cache "File-cache contracts"
 */
struct Source {
    cache::SyncRanges sync_ranges; ///< Physical dependencies survive completion/reclaim.
    cache::Object cache{cache::Kind::data, false, this, nullptr, nullptr, nullptr, nullptr};
    Domain* domain = nullptr;
    Pager* pager = nullptr; ///< Alternative to a partition-backed domain.
    vfs::Node* node = nullptr;
    Source* next = nullptr;
    Source** previous_link = nullptr; ///< Constant-time retirement from the domain.
    Source* writable_next = nullptr;
    Source** writable_link = nullptr; ///< Non-null while any shared alias may be writable.
    uint64_t writable_first = 0,
             writable_end = 0; ///< Conservative page interval, domain-exclusive.
    Resident* pages = nullptr;
    cache::PageIndex<Resident> page_index; ///< Sparse logical offsets, owned by this inode.
    uint64_t size = 0;
    void* context = nullptr;
    long (*layout)(void*, uint64_t, Layout&) = nullptr;
    RangeCache::Map range =
        nullptr; ///< Optional contiguous/hole backend; legacy page fallback remains.
    WriteBehind* write_behind = nullptr; ///< Buffered write snapshots; Domain-exclusive.
    bool relayout_pending = false;       ///< Prevent new snapshots of a retiring alias owner.
    /** Exclusive Domain/backend admission. Collect snapshots, adding cleaned
     * versions to *completed when supplied. wait=true drains; false can still
     * sleep on admission/error retirement. Device completion is not a fence. */
    long collect_writes(bool wait, unsigned* completed = nullptr);
    /// Best-effort full-window admission under exclusive Domain/backend ownership.
    /// A cursor is for foreground sync only, after write-protecting all aliases.
    void schedule_writes(WriteDispatch* deferred = nullptr, uint64_t* cursor = nullptr);
    /// Use the same snapshot pipeline for dense dirty ranges at sync. Caller
    /// holds exclusive domain and has revoked writers. Always drain residual
    /// pages through ordinary cache writeback before the final device fence.
    long drain_dense();
    /// Domain-protected observation of retained read/write windows, not an I/O barrier.
    bool pending_io() const;
    ReadAhead* read_ahead = nullptr; ///< Lazy persistent request ledger; Domain-exclusive.
    /// Sequential-read predictor, in bytes; UINT64_MAX means unset.
    uint64_t previous_read_end = UINT64_MAX;
    /// Collect matching pending pages, or all on mutation/retirement. Domain held.
    void collect_reads(uint64_t page = UINT64_MAX, bool discard = false, bool wait = true);
    /// Observe byte interval [start,end); true handles prediction even if no request fits.
    bool schedule_reads(uint64_t start, uint64_t end, bool eager = false);
    /// Attempt one read-ahead window without retaining VM or caller locks.
    void request_prefetch(uint64_t offset, uint64_t length);
    RangeCache layout_ranges; ///< Domain-exclusive, inode-incarnation-local proofs.

    /// Withdraw cached proofs before storage mutation/reuse; also cancels stale read publication.
    void invalidate_layout() {
        layout_ranges.invalidate();
    }

    long (*admit_write)(void*, uint64_t, const uint8_t*, size_t) = nullptr;
    /// Optional metadata-only update for an in-place write. Must not start
    /// I/O, allocate storage or reclaim pages under the page contents lock.
    long (*admit_overwrite)(void*) = nullptr;
    /** Reuse initialized resident storage for buffered I/O or shared write
     * faults. Hold inode and exclusive Domain admission. Supply checked kernel
     * bytes, one empty output pin per page or one no-fault scalar transfer
     * at the given user buffer position. EAGAIN requests full preparation
     * with no bytes changed, including on a partial hit. */
    long overwrite(uint64_t offset, size_t bytes, const void* data, cache::FramePin* pins = nullptr,
                   unsigned count = 0, vfs::Transfer* transfer = nullptr, size_t position = 0);
    /// Enroll a nonempty fault window in file pages before installing writable PTEs.
    /// Hold the exclusive domain through PTE publication.
    void remember_writable(uint64_t first, unsigned count);
    /** Protect all shared aliases intersecting [first, first + count) in file pages.
     * Hold the exclusive domain through the edit or writeback snapshot. An error
     * preserves the conservative bounds and requires abandoning the snapshot. */
    long protect_writes(uint64_t first = 0, uint64_t count = UINT64_MAX);
    // Optional filesystem lifecycle/inode admission, acquired before the domain.
    // The source context remains pinned by its open-file/image owner.
    long (*enter)(void*, bool writer, uint64_t& token) = nullptr;
    void (*leave)(void*, bool writer, uint64_t token) = nullptr;
    long (*try_enter_read)(void*,
                           uint64_t& token) = nullptr; ///< Optional nonblocking backend lease.
    /// Bind at creation or after draining the previous mode under the domain gate.
    void set_data_log(bool enabled);

    bool logs_data() const {
        return cache.local_dirty == &domain->logged_sources;
    }

    bool closed = false;
    bool dead = false; ///< Final unlinked owner only: no future byte observer or retry.
    void initialize(Domain&, vfs::Node&, void*, uint64_t, long (*)(void*, uint64_t, Layout&),
                    long (*)(void*, uint64_t, const uint8_t*, size_t));
    /** Resolve 1--cache::io_pages logical pages under exclusive Domain and backend admission.
     * Results are borrowed proofs valid only until admission is dropped or a
     * layout mutation begins. On error the entire output is unusable. Holes are
     * explicit empty layouts; page-I/O backends retain the one-page callback. */
    long map_range(uint64_t first, unsigned count, Layout* output);
    /** Prepare coherent byte writes without allocating filesystem storage.
     * Retire only affected layouts for growth/hole fill; retain canonical pages
     * for overwrites. Caller copies input before admission, then calls its
     * transactional backend and publishes size only for committed bytes. Failure
     * leaves existing data coherent and permits retry; no allocation to cancel.
     * replace_pages skips cold fills only for complete 4-KiB logical pages; the
     * backend must stage complete replacement bytes without reading old data.
     * replace_in_place additionally promises that an append within allocated
     * sectors leaves their physical addresses unchanged. The backend must read
     * partial-block baselines through the canonical cache and publish complete
     * replacement pages, including a zeroed tail after the new EOF. */
    long prepare_write(uint64_t offset, size_t bytes, WritePolicy policy = WritePolicy::byte_edit);
    /** Invalidate cached layout proofs and retire whole pages beyond a shrunken
     * EOF. Report a resident partial page at the earlier EOF for replacement
     * in place when that page's valid bytes or sector ownership change. */
    long prepare_truncate(uint64_t new_size, bool& resident_boundary);

    struct DemandOutput {
        uint8_t* data;     ///< Private kernel buffer, starting at this file page.
        size_t capacity;   ///< Writable bytes. No user or cache aliases permitted.
        size_t copied = 0; ///< Valid prefix only after successful canonical publication.
    };

    /** Inode read lease held, Domain unlocked. Populate a cold range from its
     * stable layout. EAGAIN selects the canonical batch path. If a competing
     * fill won, the caller must use the winning pages (copied stays zero). */
    long warm_demand(uint64_t page, unsigned maximum = 1, DemandOutput* output = nullptr,
                     memory::Folio* run = nullptr);
    /// Inode read lease held, domain unlocked. Try one aligned, cold 2 MiB
    /// range via ordinary demand windows. A partial fill remains canonical.
    /// Return the first window's status, falling back to maximum pages
    /// when a reservation would cost reclaim or the range is already hot.
    long warm_folio(uint64_t first, unsigned maximum);
    long acquire(uint64_t page, cache::Lease&); ///< Domain held; read/fill canonical data.
    /// Enter with Domain held; admitted sources release it around pinned copies.
    long read(uint64_t offset, void*, size_t, unsigned advice = TU_FADV_NORMAL);
    /// Inode lease held. Resident-only probes never fill. fill_misses enables
    /// independent I/O and requires Domain unlocked. An EAGAIN may leave a
    /// private prefix; retry before exposing the buffer to the caller.
    long read_resident(uint64_t offset, void*, size_t, bool fill_misses = false,
                       DirectRead* direct = nullptr);
    /** Admit an aligned shared write fault with inode and domain held.
     * count (1..cache::io_pages) supplies pin capacity and receives the number
     * of dirty mappings. Speculation never allocates storage or starts I/O.
     * A miss retries just the requested page. Errors leave no live pins. */
    long writable(uint64_t page, cache::FramePin* pins, unsigned& count);
    /** Retire a page-index range under exclusive Domain and filesystem mutation
     * admission. Revokes translations, drains writes/I/O and removes aliases before
     * storage reuse; failure leaves remaining backing owned. May retire a prefix.
     * Retained pages outside the range must keep their existing storage mappings. */
    long retire_range(uint64_t first, uint64_t count);
    long discard(); ///< Domain held; shootdown, flush, alias retirement.
    /** Domain and filesystem mutation admission held. Complete this inode's
     * canonical data before its partition-relative metadata byte range. A zero
     * metadata length is valid for an already-unlinked FAT entry. The backend
     * must guarantee allocation/reachability is already durable, or enable
     * Domain::metadata_dependencies and attribute every publication to its Source.
     * Unknown owners or range overflow drain the mount; otherwise only this
     * inode and its physical dependencies complete before one device fence.
     * Full/data-only intent may share packed metadata storage.
     * This does not clear any filesystem-wide deferred mutation generation. */
    long sync(uint64_t metadata_offset, size_t metadata_bytes, vfs::SyncIntent);
    void destroy(bool abandon_unlinked_data =
                     false); ///< No mappings remain; called before destroying the enclosing inode.
};
}
