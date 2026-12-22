// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <kernel/wait.hpp>
#include <kernel/page_index.hpp>
#include <kernel/writeback_state.hpp>
#include <kernel/cache_readahead.hpp>
#include <kernel/cache_mappings.hpp>
#include <kernel/owned_pages.hpp>

namespace kernel::memory {
class Folio;
}

namespace kernel::vfs {
struct Transfer;
}

namespace kernel::cache {
constexpr unsigned index_shards = 16; ///< Lock striping, independent of capacity.
constexpr size_t page_size = Readahead::page_bytes;
constexpr unsigned io_pages =
    Readahead::maximum; ///< Maximum logical pages in a pipelined read window.
constexpr unsigned write_io_pages =
    128; ///< Bounded dirty snapshot, independent of device request size.
// Bootstrap reserve and the largest whole chunk addressable by a 32-bit slot.
constexpr unsigned capacity = 128, metadata_reserve = 8,
                   maximum_capacity = UINT32_MAX - (capacity - 1);
/// Change admission budget in thread context; shrinking requires prior reclaim.
long configure(unsigned pages);
/// Current soft admission ceiling; a relaxed observation is not a reservation.
unsigned budget();
/// Data working set in pages, excluding the metadata progress reserve.
/// Samples available RAM independently of the descriptor high-water mark.
unsigned data_budget();
/// Estimate whether a cold batch can use existing frames or RAM above the
/// reserve. May change immediately. Index admission makes the actual decision.
bool can_back_data(unsigned pages);
/// Sleepable demand-side growth when the daemon is outrun by clean readers.
void grow_for_demand();
enum class Kind { data, metadata };
struct Object;

/// Dirty inodes of one mounted filesystem. Protected by the cache index.
struct DirtySet {
    Object* first = nullptr;
};
struct Entry; // Private cache descriptor; intrusive dirty links require no allocation.

/** Borrowed writeback snapshot. Indices are strictly increasing, possibly
 * nonconsecutive. Only the callback may access the pinned, locked frames.
 * The callback must retire every device request before returning. */
struct WriteVector {
    Entry* const* entries;
    unsigned count;
    uint64_t page(unsigned i) const;    ///< Logical page number for i < count.
    const void* data(unsigned i) const; ///< One complete, immutable page.
};

/** Counted backing incarnation, not a pathname or raw inode number. Its context
 * retains mount/device lifetime through indexed pages and asynchronous work.
 * Backend callbacks run in sleepable thread context outside the cache index.
 * A one-page read initializes holes/tails itself. Write errors retain dirty
 * bytes; EAGAIN alone permits retry without replaying published work.
 * @see @ref md_docs_2vm-cache "Identity and authority"
 */
struct Object {
    Kind kind;
    bool writable;
    void* context;
    long (*read)(void*, uint64_t page, void* data);
    long (*write)(void*, uint64_t page, const void* data);
    long (*flush)(void*);
    void (*destroy)(Object*);
    unsigned references = 1;
    /// Backend writes retire device access before returning. Background completion
    /// may clean matching versions; explicit flush must fence even an empty cache.
    bool completion_clean = false;
    uint64_t identity = 0; ///< Nonrecycled cache incarnation for nonowning refault history.
    long failure = 0;
    WritebackErrors errors{};  ///< Published independently of page residency.
    thread::Mutex writeback{}; // One flush transaction per backing identity.
    // Optional backend media barrier, paired on the first/last frozen owner.
    // Admission runs under writeback serialization, outside the index lock.
    long (*begin_read)(void*) = nullptr;
    void (*end_read)(void*) = nullptr;
    long (*begin_write)(void*, uint64_t& epoch) = nullptr;
    bool (*end_write)(void*) = nullptr;
    uint64_t exclusive = 0; // Admission token; ordinary aliases cannot acquire/flush.
    // Optional synchronous completion adapters to asynchronous device requests.
    // Each callback owns all supplied buffers until it returns; no partial success.
    // EAGAIN guarantees no submission. max_io_pages must be in [1, io_pages].
    unsigned max_io_pages = 1;
    unsigned max_write_pages = 0; ///< Zero uses max_io_pages for legacy callbacks.
    long (*read_pages)(void*, uint64_t, void* const*, unsigned) = nullptr;
    long (*write_pages)(void*, uint64_t, const void* const*, unsigned) = nullptr;
    /// Optional filesystem adapter able to submit scattered ranges in one device batch.
    long (*write_vector)(void*, WriteVector) = nullptr;
    unsigned dirty_pages = 0;          ///< Indexed dirty pages, protected by the cache index.
    unsigned descendant_dirty = 0;     ///< Managed inode pages charged to this filesystem.
    unsigned descendant_reserved = 0;  ///< Child publication credits, separate from our own.
    unsigned reserved_dirty = 0;       ///< Protected by the cache index and publication gate.
    thread::InodeRwLock publication{}; ///< Excludes writeback during a prepared edit's publication.
    /// Backend admission held. Drain before a sync snapshot and report cleaned
    /// pages, so pressure callers count progress made by previously submitted I/O.
    long (*drain_async_write)(void*, unsigned& completed) = nullptr;
    bool (*collect_async_io)(void*) = nullptr; ///< Nonblocking admission; false retries later.
    /// Optional caller-admitted persistent pipeline; true handles this observation.
    bool (*observe_async_read)(void*, uint64_t start, uint64_t end, bool eager) = nullptr;
    Readahead readahead{}; ///< Predictor protected by the cache index.
    bool (*reclaim_page)(void*, uint64_t, bool age) = nullptr; ///< Called outside cache locks.
    /// Set before the first insertion and immutable until all entries retire.
    /// Managed owners revoke mappings and aliases before explicit invalidation.
    bool managed = false;
    /// Per-domain count of indexed managed slots, including in-flight fills.
    /// Updated under index_lock. The domain outlives all its indexed entries.
    unsigned* managed_slots = nullptr;
    Object* budget_parent = nullptr; ///< Aggregate filesystem dirty admission, not page identity.
    long (*enter_flush)(void*, bool background) = nullptr;
    void (*leave_flush)(void*) = nullptr;
    void* mask_context = nullptr;
    unsigned (*owned_sectors)(void*, uint64_t page) = nullptr; ///< Physical adapter only.
    unsigned frozen = 0; // Atomic snapshots; writers hold writeback + index lock.
    // Private index-lock state. Dirty pages own indexed references; a budget parent
    // must outlive every child, including outstanding writeback selection pins.
    // One pointer per lock stripe. Sparse/single-page objects allocate no branches.
    PageIndex<Entry> pages[index_shards]{};
    Entry* resident_head = nullptr; ///< List for whole-object epoch retirement.
    Entry* dirty_head = nullptr;
    Entry* dirty_tail = nullptr;
    // The envelope is conservative until the final clean transition. No
    // allocation or per-page tree node is needed to cluster dense writes.
    uint64_t dirty_low = 0, dirty_high = 0;
    unsigned dirty_run = 0;          ///< Adjacent tail length, saturated at one write window.
    DirtySet* local_dirty = nullptr; ///< Optional per-mount queue for foreground writeback.
    Object* local_previous = nullptr;
    Object* local_next = nullptr;
    Object* member_previous = nullptr;
    Object* member_next = nullptr;
    Object* members_head = nullptr;
    Object* members_tail = nullptr;
    Object* device_previous = nullptr;
    Object* device_next = nullptr;
    bool background_busy = false;
    /// Optional demand-side headroom preparation, outside cache locks. The caller
    /// of observe_read must hold backend/domain admission; never called by worker.
    bool (*prepare_read_ahead)(void*, unsigned pages) = nullptr;
    uint64_t read_generation = 1; ///< Queued mapping proof; invalidation never reuses a generation.
    // Optional nonblocking logical-source admission, before the cache writeback
    // gate. Success retains mapping/lifecycle proof through completion; token is
    // private to this exact job. Install both callbacks together. Refusal drops
    // speculation, never demand data. Neither callback may wait for admission.
    long (*enter_read_ahead)(void*, uint64_t generation, uint64_t first, unsigned count,
                             uint64_t& token) = nullptr;
    void (*leave_read_ahead)(void*, uint64_t token) = nullptr;
    /// Optional asynchronous owner of logical dirty pages. Called with an
    /// object pin and no cache locks. Must never wait for a provider reply.
    void (*queue_writeback)(void*) = nullptr;

    bool accepts_writes() const {
        return writable && (write || queue_writeback);
    }

    Mappings mappings{}; ///< Common VM reverse mappings; cold for ordinary buffered I/O.
};

/// Rotate one dirty candidate. Caller holds the mount domain through use.
Object* next_dirty(DirtySet&, bool* multiple = nullptr);
void retain(Object&);
void release(Object*);

/** Resident-frame pin without a contents lock. Used by VM ownership adapters,
 * never as independent write authority. An adapter must revoke all translations
 * before returning the final pin and must serialize writable mappings against
 * writeback. Destruction only drops an index pin; it invokes no backend callback.
 */
class FramePin {
public:
    FramePin() = default;
    FramePin(const FramePin&) = delete;
    FramePin& operator=(const FramePin&) = delete;
    FramePin(FramePin&&);
    FramePin& operator=(FramePin&&);
    ~FramePin();

    /** Probe managed data under a stable file layout. Sample consecutive
     * page numbers into empty output pins. Skip the demand page, gaps,
     * busy or unpublished entries. No allocation, aging, I/O or waits.
     * Each nonempty result owns one pin independently of the other hits. */
    static void try_range(Object&, uint64_t first, unsigned count, uint64_t demand,
                          FramePin* output);
    void reset();
    uint64_t physical() const;

    explicit operator bool() const {
        return entry_ != nullptr;
    }

private:
    friend class Lease;
    friend class ResidentBatch;
    friend uint64_t user::owned::adopt_cache(FramePin&&);
    friend void user::owned::release(user::owned::Page&);
    friend void user::owned::lock_mapping(uint64_t, bool);
    friend void user::owned::unmap_and_release(uint64_t, user::Space&, uintptr_t);
    user::owned::Page& owner() const;
    static void return_loan(user::owned::Page&);
    /// A live cache loan pins both the acquisition payer and the backing.
    static user::workload::Controller* loan_owner(user::owned::Page&);
    void* entry_ = nullptr;
};

/** Non-mappable reservation of a managed replacement entry. Unlike FramePin,
 * this may pin uninitialized private storage. It grants no byte or PTE access;
 * only publication initializes it. Cancellation drops the pin before retirement. */
class ReplacementPin {
public:
    ReplacementPin() = default;
    ReplacementPin(const ReplacementPin&) = delete;
    ReplacementPin& operator=(const ReplacementPin&) = delete;
    ~ReplacementPin();
    void reset();

private:
    friend long prepare_replacements(Object&, const uint64_t*, ReplacementPin* const*, unsigned,
                                     const uint8_t*);
    friend long publish_replacements(Object&, ReplacementPin* const*, const void* const*, unsigned);
    friend void release_replacements(ReplacementPin* const*, unsigned);
    void* entry_ = nullptr;
    const uint8_t* prefilled_ = nullptr; ///< Immutable source address until publication/reset.
};

/** Short, ordered contents lease for an existing range of managed pages.
 * Caller owns stable inode layout in sleepable context. Never hold another
 * contents lock, run a backend fill or fault on user memory while acquired.
 * Destructor releases all contents locks before returning the index pins.
 */
class ResidentBatch {
public:
    ResidentBatch() = default;
    ResidentBatch(const ResidentBatch&) = delete;
    ResidentBatch& operator=(const ResidentBatch&) = delete;
    ~ResidentBatch();

    /// Acquire exactly count adjacent pages (1..io_pages). A miss returns
    /// EAGAIN with no retained pins, even after a partial resident hit.
    long acquire(Object&, uint64_t first, unsigned count);
    /// Copy valid bytes into checked kernel RAM. No allocation or I/O.
    long read(unsigned within, void* destination, size_t bytes) const;
    /** Direct transfer through validated, non-aliasing RAM. Position is
     * relative to the user buffer. A non-null admit prepares a write and
     * must never block or allocate. EAGAIN requests ordinary staged I/O. */
    long transfer(vfs::Transfer&, size_t position, unsigned within, size_t bytes,
                  void* context = nullptr, long (*admit)(void*) = nullptr);
    /// Caller has admitted mutation. Dirty all versions before the first
    /// copy. Refuse a partial range, a frozen object or a poisoned device.
    long store(unsigned within, const void* source, size_t bytes);
    /** Transfer all pins for a shared write fault. Caller has prepaid
     * dirty credits and authorized the complete window. Output pins must
     * be empty. Failure never exports a partially writable interval. */
    long writable_frames(FramePin* output, unsigned count);

private:
    long dirty_all();
    Entry* entries_[io_pages];
    unsigned count_ = 0;
    void reset();
};

/** Pinned, initially unread canonical destinations for detached read I/O.
 * prepare leaves contents unlocked. lock revalidates that no intervening fill or
 * writer initialized a page; finish publishes only after a successful locked
 * device collection. Cancellation removes only our otherwise-unowned empty slots.
 * The source owns layout/lifetime admission and serializes this object. */
class ReadBatch {
public:
    ReadBatch() = default;
    ReadBatch(const ReadBatch&) = delete;
    ReadBatch& operator=(const ReadBatch&) = delete;
    ~ReadBatch();
    /// Reserve 1..io_pages destinations without publishing initialized bytes.
    /// An optional aligned run funds only this window's previously cold slots.
    long prepare(Object&, uint64_t first, unsigned count, memory::Folio* run = nullptr);
    /** Lock a prepared, unlocked batch in page order and revalidate. A failed
     * revalidation still leaves locks held: discard the device result, then
     * unlock() or finish(false). */
    bool lock();
    void unlock(); ///< Release contents while keeping the pending reservation pins.
    /// Release every pin/lock. publish=true requires successful, validated I/O.
    void finish(bool publish);
    /// Borrowed private destination; access only under this batch's contents locks.
    void* data(unsigned index) const;
    /// Borrowed from the pending pin until finish().
    user::workload::Controller* payer() const;

private:
    Entry* entries_[io_pages]{};
    unsigned count_ = 0, locked_ = 0;
};

/** Versioned immutable writeback snapshot. The caller owns the scratch buffer
 * and layout pins through completion. Pending entries remain dirty/charged;
 * completion cleans only matching versions, so concurrent redirtying survives.
 * Caller serializes snapshot/flush/retirement through backend admission and
 * revokes writable mappings before prepare; ordinary redirtying may continue. */
class WritebackBatch {
public:
    static constexpr unsigned maximum = write_io_pages;
    WritebackBatch() = default;
    WritebackBatch(const WritebackBatch&) = delete;
    WritebackBatch& operator=(const WritebackBatch&) = delete;
    ~WritebackBatch();
    /// Start a page-ordered walk of a dense dirty window for a foreground
    /// sync. Caller excludes further mutations. False selects age order.
    static bool dense_window(Object&, uint64_t& first);
    /** Reserve up to maximum_pages dirty entries, excluding other flights.
     * Hold backend layout admission. With cursor, advance through at most
     * maximum_pages logical keys. Otherwise take the oldest dirty pages.
     * Contiguous claims start with the oldest dirty page and stop at the
     * first gap. A single range backend can complete each claim independently.
     * EAGAIN means no selection. Any claim requires finish, even on abort. */
    long claim(Object&, unsigned maximum_pages, uint64_t* cursor = nullptr,
               bool contiguous = false);
    /** Claim multiple small dirty files that share a foreground fence.
     * The caller holds exclusive domain admission through completion and
     * revokes mappings first. False leaves all ownership with the caller.
     * On success entries are grouped by owner in ascending page order. */
    bool claim_group(DirtySet&);
    /// Owning object for a claimed snapshot slot, pinned through finish().
    Object& owner(unsigned index) const;
    /// Stable first-touch payer, borrowed through snapshot completion.
    user::workload::Controller* payer(unsigned index) const;
    /** Copy in logical-page order into count() * page_size bytes of private
     * caller storage. Hold the layout stable and exclude writable mappings
     * through capture. Keep this snapshot immutable until device retirement. */
    long capture(void* snapshot);
    /** Retire after device access ends. Nonzero error keeps pages dirty; EAGAIN
     * denotes refused admission, other errors poison the backing. Returns only
     * matching dirty versions cleaned, for pressure-progress accounting. */
    unsigned finish(long error);

    unsigned count() const {
        return count_;
    }

    /// Logical page corresponding to a packed snapshot slot; UINT64_MAX if out of range.
    uint64_t page(unsigned index) const;

private:
    void order_pages();
    Entry* entries_[maximum]{};
    uint64_t versions_[maximum]{};
    unsigned count_ = 0;
    bool captured_ = false;
};

// A lease serializes page contents. Drop it before flush/reclaim or acquiring
// another page; filesystem transactions must stage multi-page changes separately.
// All leases are kernel-only, single-thread owners, and cannot escape to userspace.
class Lease {
public:
    constexpr Lease() = default;
    Lease(const Lease&) = delete;
    Lease& operator=(const Lease&) = delete;
    Lease(Lease&&);
    Lease& operator=(Lease&&);
    ~Lease();
    const uint8_t* data() const;
    // Grants write access and marks dirty before returning the pointer.
    uint8_t* writable();
    void reset();
    /// Transfer this lease's resident pin, releasing its contents lock. Only
    /// dynamically backed data pages qualify; metadata reserve pages do not.
    bool pin_frame(FramePin&);

    explicit operator bool() const {
        return entry_ != nullptr;
    }

private:
    friend long store(Object&, uint64_t, const void*, size_t, uint64_t);
    friend long acquire(Object&, uint64_t, Lease&, uint64_t);
    friend long acquire_resident(Object&, uint64_t, Lease&, uint64_t);
    void* entry_ = nullptr;
};

// Returns EAGAIN when all eligible slots are dirty/pinned/reserved. No hidden
// writeback or allocation occurs under the index lock. Object pins must already
// be held by callers, and an output lease must be empty.
long acquire(Object&, uint64_t page, Lease&, uint64_t owner = 0);
/// Resident-only lookup: EAGAIN has no I/O/allocation effects. Caller pins layout.
long acquire_resident(Object&, uint64_t page, Lease&, uint64_t owner = 0);
/// Sample a managed resident page. Never initiates I/O or waits for its contents.
bool resident(Object&, uint64_t page);
/** Bounded replacement admission under one index transaction. Unique logical
 * pages and empty output pins are required. Allocation/waits occur outside index
 * locks. Failure leaves every output empty and existing contents unchanged;
 * newly indexed clean entries remain for owner cancellation/reuse. An optional
 * count-page kernel buffer may prefill unpublished append frames. Hold exclusive
 * inode admission and retain immutable input through publication or cancellation.
 * Preloading grants neither initialized state nor a dirty version. */
long prepare_replacements(Object&, const uint64_t* pages, ReplacementPin* const*, unsigned count,
                          const uint8_t* append = nullptr);
/** Publish complete prepared pages with ordered contents locks and one dirty
 * index update. Caller retains inode/publication admission and immutable input.
 * No allocation or backend call; every fallible check precedes byte publication. */
long publish_replacements(Object&, ReplacementPin* const*, const void* const*, unsigned count);
/// Drop a bounded pin batch under one index admission; empty pins are allowed.
void release_replacements(ReplacementPin* const*, unsigned count);
/** Exact buffered kernel read; a failure may have copied a prefix. Caller pins
 * the backing and supplies stable contents/extent through its media epoch. No
 * userspace pointer is accepted here. Drops each lease before the next page. */
/** Best-effort bounded demand warming. No ownership transfer or dirty publication;
 * callers may fall back to single-page demand acquisition on any failure. */
long warm(Object&, uint64_t first_page, unsigned pages, uint64_t owner = 0);
long read(Object&, uint64_t offset, void*, size_t bytes, uint64_t owner = 0,
          uint64_t extent_end = 0);
/** Copy checked kernel bytes into the canonical cache. Full-page replacement
 * skips the backend read; partial pages retain untouched bytes. Caller holds
 * publication admission and the backing epoch. Errors may leave a dirty prefix. */
long store(Object&, uint64_t offset, const void*, size_t bytes, uint64_t owner = 0);
/** Indexed observation of dirty pages in a bounded range (at most 128 pages).
 * This is not an exclusion lease: callers retain their ownership/publication
 * admission when using it to skip redundant writeback before retirement. */
bool has_dirty(Object&, uint64_t first, unsigned pages);
/** Retire clean physical aliases in a half-open page interval, atomically.
 * The caller pins the object, excludes new accesses and has drained speculation.
 * Dirty/pinned/failed state is refused, never flushed or partially invalidated.
 * Final object references are released outside all cache locks.
 */
/// Ownership retirement may preserve the predictor when disk layout is unchanged.
/// abandon_dirty requires trusted ownership proof: an irreversibly dead managed
/// range or an unpublished duplicate. Physical shadows never use this option.
/// Exclude observers and reuse until return.
/// Only final asynchronous provider retirement may discard failed snapshots.
/// It never bypasses pins, freeze, publication or writeback admission.
/// wait_serialization lets sleepable owners wait for publication/writeback locks;
/// the caller must hold no contents lease or lock needed by that I/O. Pinned or
/// dirty pages still return EBUSY. Nonblocking reclaim keeps the default false.
/// removed optionally reports exact committed entry removals (zero on refusal).
long invalidate(Object&, uint64_t first, uint64_t count, uint64_t owner = 0,
                bool reset_predictor = true, bool abandon_dirty = false,
                bool wait_serialization = false, unsigned* removed = nullptr);

/** Completion-only bounded progress. pages counts attempted snapshot pages,
 * including redirtied pages; it is a work budget, not a persistence promise. */
struct WritebackResult {
    long error;
    unsigned pages;
};

WritebackResult writeback(Object&, unsigned maximum, uint64_t owner = 0, bool held = false,
                          uint64_t first = 0, uint64_t count = UINT64_MAX / page_size + 1);
/// Proportional producer delay above the device's background watermark, in ns.
uint64_t dirty_delay(Object&, unsigned reserve = 0);
long flush(Object&, uint64_t owner = 0);
/** Fence completed writes without draining dirty pages. The caller supplies the
 * complete dependency closure first and excludes new structural publication.
 * Uses normal epoch, poison, serialization and fence accounting checks. */
long fence(Object&, uint64_t owner = 0);
/// Trusted extent owner already holds the external flush gate.
long flush_held(Object&, uint64_t owner = 0);

/** Ordered, synchronous dependency completion. The caller pins all objects and
 * excludes changes to its dependency graph. Each half-open page range completes
 * writes and a successful fence before the next starts. Failure leaves later
 * dependencies untouched and dirty/failing backing retained; nothing is replayed.
 * held means the trusted owner already holds that object's external flush gate.
 * Packed physical pages may incidentally persist neighboring metadata records. */
struct Dependency {
    Object* object;
    uint64_t first, count, owner = 0;
    bool held = false;
};

long complete(const Dependency*, unsigned count);
long flush_range(Object&, uint64_t first, uint64_t count, uint64_t owner = 0, bool held = false);
/** Reserve publication of a bounded prepared edit. Call with no page leases;
 * may perform writeback to reduce dirty pressure before returning. Success holds
 * the publication gate until end_publication(). Never call flush while holding
 * this gate. The page bound includes unaligned physical-page coverage. */
/** Concurrent publication requires externally disjoint inode/group ownership.
 * A failed admission has no side effects and never performs writeback. Release
 * both backend/domain locks before making progress and retrying. Each lease owns
 * its exact credits; flush/invalidate take exclusive publication admission. */
long begin_shared_publication(Object&, unsigned pages, unsigned& token, uint64_t owner = 0);
void end_shared_publication(Object&, unsigned pages, unsigned token);
long begin_publication(Object&, unsigned pages, uint64_t owner = 0);
void end_publication(Object&);
/// Execute one queued speculative read. No request means false; errors are discarded.
bool readahead_step();
/** Queue a best-effort bounded read; caller validates the backing extent and
 * owns a frozen/exclusive media view. Returns false on pressure/duplicate work.
 * Retirement must drain_readahead before relinquishing that view. */
bool prefetch(Object&, uint64_t first_page, unsigned pages, uint64_t owner = 0);
/// Cancel queued speculation and wait for its active I/O before media retirement.
void drain_readahead(Object&);
/// Nonblocking queue cancellation plus generation advance. Caller excludes layout
/// changes/readers; active work must revalidate its generation after admission.
void cancel_readahead(Object&);
/// Observe one logical or physical stream; the object owns its predictor.
void observe_read(Object&, uint64_t start, uint64_t end, uint64_t limit, uint64_t owner = 0,
                  bool eager = false);
/// Submit one admitted page window without moving the automatic stream predictor.
void request_read_ahead(Object&, uint64_t first_page, uint64_t end_page);
// Exclusive writable epoch: invalidate clean aliases, reject dirty/pinned/failed
// state, and retain the backend owner until clean final release. No implicit flush.
long claim(Object&, uint64_t& owner);
/// wait_writeback waits for the mutex only; pinned/dirty pages still refuse.
long unclaim(Object&, uint64_t owner, bool wait_writeback = false);
void poison(Object&, long error);
// Admission returns EBUSY rather than waiting for a concurrent writeback owner.
// First admission excludes backend mutations, refuses pinned/dirty/failed pages,
// and invalidates clean cached data. Further owners share that stable epoch.
// Caller owns a reference and must balance each success before releasing it.
long freeze(Object&);
void thaw(Object&);
/// Visit at most maximum reclaimable entries, also freeing orphan frames from
/// epoch transitions. Returns dropped indexed-object references, not frame count.
/// age=true grants referenced/hot pages extra passes; false explicitly reclaims
/// eligible pages. Owner callbacks may refuse; scan order rotates between calls.
size_t reclaim(size_t maximum = capacity, bool age = false,
               user::workload::Controller* target = nullptr);

/** Monotonic diagnostic counters. Values are independent relaxed snapshots;
 * use quiescent before/after samples for exact deltas. They grant no authority. */
struct Counters {
    uint64_t hits, misses, fills, fill_errors, writes, fences, reclaimed, pressure;
    uint64_t read_requests, write_requests, readahead_queued, readahead_completed;
    uint64_t writeback_batches, throttles;
};

Counters counters();
/// Idempotent bounded collector registration; success retains the identity until untrack_io().
/// Failure retains nothing and leaves progress/lifetime responsibility with the caller.
bool track_io(Object&);
/// Drop the registry reference after all windows retire; an executing callback retains its own pin.
void untrack_io(Object&);
/// Account externally owned canonical read flights in the ordinary cache counters.
/// Account a backend fill batch, including synchronous demand fills.
void submitted_read(unsigned pages, bool speculative = true);
void completed_read(bool published, unsigned failed_pages = 0);
/// Second-chance replacement policy, called under the managed owner gate.
bool cold(Object&, uint64_t page);
/// Record completed managed retirement; the owner holds exclusive domain admission.
void evicted(Object&, uint64_t page);
/// Diagnostic indices: refaults, evictions, shard hits, allocated descriptors.
uint64_t metric(unsigned index);

struct Statistics {
    unsigned resident, pinned, dirty, failed;
    unsigned budget, frames; ///< Admission limit and dynamically allocated physical pages.
};

Statistics statistics();
/// Physical backing owned by the cache, including reusable frames. O(1) sample.
unsigned backing_pages();
// One bounded backing flush per step; worker starts after deterministic boot tests.
bool writeback_step(bool pressure = true); ///< Pressure bypasses dirty-age delay.
/// Sleepable boot admission after fixed-pool self-tests, before filesystem mounts.
void enable_demand_growth();

/**
 * Per-journal deadline worker. A busy filesystem may sleep for admission
 * without holding up page reclaim or commits on other filesystems.
 * Start once before the first edit. Retire outside all filesystem leases.
 */
class CommitWork {
public:
    /// Start in thread context. False means the worker could not be funded.
    bool start(void* context, thread::Function commit);
    /// Arm on the first dirty buffer. Subsequent edits cannot postpone the
    /// original deadline (absolute clock::now() nanoseconds).
    void schedule(uint64_t deadline_ns);
    /// Cancel queued work and join a callback already in progress.
    void retire();
    /// Request early release from the oldest dirty volume under RAM pressure.
    static void expedite();

private:
    void run();
    void unlink();
    void* context_ = nullptr;
    thread::Function commit_ = nullptr;
    thread::Thread* worker_ = nullptr;
    thread::WaitQueue events_;
    uint64_t deadline_ = UINT64_MAX;
    bool stopping_ = false;
    CommitWork *previous_ = nullptr, *next_ = nullptr;
};

bool start_writeback();
#if TUNIX_SELF_TESTS
/// Boot-test-only failpoint; never enabled once userspace has started.
void fail_next_frame_allocation(unsigned successes = 0);
void fail_next_descriptor_allocation();
void fail_next_branch_allocation();
#endif
void self_test();
}
