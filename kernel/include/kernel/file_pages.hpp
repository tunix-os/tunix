#pragma once
#include <kernel/file_cache.hpp>
#include <kernel/file_layout.hpp>
#include <kernel/object_index.hpp>
#include <kernel/block_device.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::vfs {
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
struct ReadAhead;
struct WriteBehind;

enum class WritePolicy {
    byte_edit,             ///< Backend needs existing page contents.
    replace_pages,         ///< Complete-page replacements can skip old fills.
    replace_in_place       ///< Layout and bytes publish together without replacing the frame.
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
    Source* sources = nullptr;
    Source* writable_sources = nullptr; ///< Only inodes that may have writable shared PTEs.
    Resident* resident = nullptr;
    Resident* oldest = nullptr;
    Resident* spare_residents =
        nullptr; ///< At most io_pages detached descriptors, enough for one fill window.
    unsigned spare_count = 0; ///< Pressure callbacks and destruction release idle descriptors.
    /// Buffered structural metadata uses per-inode ranges plus conservative
    /// whole-domain closure for mutations without a complete owner proof.
    bool metadata_dependencies = false;
    bool full_sync_required = true; ///< Unknown/retired dependency owners require closure.
    unsigned pages = 0;          ///< Published and pending logical residents charged to this mount.
    unsigned pending_writes = 0; ///< Versioned snapshots still charged to dirty residency.
    unsigned pending_reads = 0;  ///< Included in pages; capped to preserve demand headroom.
    cache::DirtySet dirty_sources;
    bool prefer_physical = true; ///< Alternate inode and physical work when both are dirty.
    unsigned readers = 0;        ///< Current shared domain owners, diagnostic only.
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
    ObjectIndex alias_index;
    SpinLock alias_lock;
    /// Cold demand readers coalesce by inode/page; no mount gate spans media I/O.
    thread::Mutex demand_gates[64];
    alignas(16) uint8_t staging[4096]{};
    uint8_t admission[4096]{};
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
    long sync(); ///< Caller owns gate; drains inode data before physical metadata.
    cache::WritebackResult writeback(unsigned maximum); ///< Gate held; no persistence fence.
    long reserve(unsigned pages);
    long revoke_writers();
    /// Reclaim one cold candidate and eligible adjacent pages; zero means progress.
    long trim_one(Source* except = nullptr);
    long route_read(uint64_t offset, void*, size_t);
    long route_write(uint64_t offset, const void*, size_t);
    unsigned owned_mask(uint64_t physical_page);
};

/** Operation-owned canonical replacement reservation. Backend inode admission
 * precedes prepare/finish's exclusive Domain gate. publish uses shared Domain
 * admission and a backing publication credit; it allocates nothing. No content
 * lock survives a callback. Cancelled new pages never mask physical writeback. */
struct WriteBatch {
    static constexpr unsigned capacity = 18;
    Source* source = nullptr;         ///< Bound inode; retained by the enclosing operation.
    const WritePage* input = nullptr; ///< Borrowed immutable replacements through finish().
    unsigned used = 0; ///< Prepared prefix requiring release, including failed preparation.
    bool layout_change = false; ///< Relayout publication requires an exclusive Domain gate.

    struct Page {
        Resident* resident = nullptr;
        Resident* replacement = nullptr; ///< Staged alias owner for the same logical page.
        cache::ReplacementPin pin;
        bool created = false;
    } pages[capacity];

    ~WriteBatch(); ///< Requires finish under Domain admission before destruction.
    /// Reserve/initialize without exposing bytes; finish() is required even on partial failure.
    long prepare(Source&, const WritePage*, unsigned);
    /// Publish without allocation. Hold Domain exclusive if layout_change is set.
    long publish();
    /// Exclusive Domain admission; release reservations and schedule eligible write snapshots.
    void finish();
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
    vfs::Node* node = nullptr;
    Source* next = nullptr;
    Source** previous_link = nullptr; ///< Constant-time retirement from the domain.
    Source* writable_next = nullptr;
    Source** writable_link =
        nullptr; ///< Non-null after first shared write fault, under domain exclusion.
    Resident* pages = nullptr;
    ObjectIndex page_index; ///< Sparse ordered logical offsets; nodes live in residents.
    uint64_t size = 0;
    void* context = nullptr;
    long (*layout)(void*, uint64_t, Layout&) = nullptr;
    RangeCache::Map range =
        nullptr; ///< Optional contiguous/hole backend; legacy page fallback remains.
    WriteBehind* write_behind = nullptr; ///< Buffered write snapshots; Domain-exclusive.
    bool relayout_pending = false; ///< Prevent new snapshots of a retiring alias owner.
    /** Exclusive Domain/backend admission. Collect snapshots, adding cleaned
     * versions to *completed when supplied. wait=true drains; false can still
     * sleep on admission/error retirement. Device completion is not a fence. */
    long collect_writes(bool wait, unsigned* completed = nullptr);
    /// Best-effort full-window admission under exclusive Domain/backend ownership.
    void schedule_writes();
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
    // Optional filesystem lifecycle/inode admission, acquired before the domain.
    // The source context remains pinned by its open-file/image owner.
    long (*enter)(void*, bool writer, uint64_t& token) = nullptr;
    void (*leave)(void*, bool writer, uint64_t token) = nullptr;
    long (*try_enter_read)(void*,
                           uint64_t& token) = nullptr; ///< Optional nonblocking backend lease.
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
    /** Ext2 inode read lease held, Domain unlocked. Populate one random/faulted
     * range from its stable layout. EAGAIN selects the canonical batch path. */
    long warm_demand(uint64_t page, unsigned maximum = 1);
    long acquire(uint64_t page, cache::Lease&); ///< Domain held; read/fill canonical data.
    /// Enter with Domain held; admitted sources release it around pinned copies.
    long read(uint64_t offset, void*, size_t, unsigned advice = TU_FADV_NORMAL);
    /// Inode lease held. Resident-only probes never fill. fill_misses enables
    /// independent I/O and requires Domain unlocked. An EAGAIN may leave a
    /// private prefix; retry before exposing the buffer to the caller.
    long read_resident(uint64_t offset, void*, size_t, bool fill_misses = false);
    long writable(uint64_t page, cache::FramePin&); ///< Mutation reservation and domain held.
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
