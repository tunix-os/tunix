#include <kernel/storage_profile.hpp>
#include <kernel/tuning.hpp>
#include <kernel/scratch.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/heap.hpp>
#include <kernel/cache_policy.hpp>
#include <new>
#include <kernel/file_cache.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <kernel/wait.hpp>
#include <kernel/debug.hpp>
#include <kernel/virtual_memory.hpp>
#include <tunix/abi.h>

namespace kernel::cache {
/** Stable descriptor shared by indexed residency, dirty lists and short pins.
 * Contents locks protect bytes/versions; index admission protects membership,
 * pin counts and pending-I/O state. A pin outlives every contents-lock holder,
 * so reclaim cannot recycle storage underneath a sleeping waiter or completion.
 */
struct Entry {
    Entry* next = nullptr;
    Entry* previous_resident = nullptr;
    Entry* next_resident = nullptr;
    Entry* dirty_previous = nullptr;
    Entry* dirty_next = nullptr;
    uint64_t dirty_since = 0;
    Object* object = nullptr;
    uint64_t page = 0;
    unsigned pins = 0;
    uint64_t version = 0; ///< Writeback can clean only the version its snapshot captured.
    bool initialized = false, dirty = false;
    thread::Mutex contents;
    bool referenced = false, hot = false;
    bool write_pending = false; ///< Protected by index; a WritebackBatch owns the pin.
    unsigned slot = 0;
    uint64_t frame = 0;
    uint8_t* bytes = nullptr;
};

namespace {
// Descriptors grow in stable chunks. Their addresses cannot move while a frame
// pin, dirty list, or sleeping contents waiter retains one. Empty trailing chunks
// retire only after a fenced shrink. Data frames reclaim independently.
constexpr unsigned chunk_size = capacity;
constinit Entry initial_entries[capacity]{};

struct Pool {
    // A directory leaf covers 256 MiB of payload. Size the outer directory
    // from installed memory, and publish leaves only as the cache grows.
    struct Leaf {
        Entry* chunks[512];
    };

    Leaf** directory = nullptr;
    unsigned leaves = 0;
    unsigned allocated = capacity;

    Entry& operator[](unsigned slot) const {
        if (slot < chunk_size)
            return initial_entries[slot];
        const auto chunk = slot / chunk_size;
        return directory[chunk / 512]->chunks[chunk % 512][slot % chunk_size];
    }

} entries;

thread::Mutex pool_growth;
bool automatic_growth = false;
// Prepaid physical storage for the metadata progress reserve. Ordinary data
// cannot use these descriptors, even before the dynamic pool has grown.
alignas(4096) uint8_t emergency[metadata_reserve][page_size]{};
unsigned page_budget = capacity;
unsigned selection_limit = capacity; // Fences the tail while configure checks for live pins.
unsigned data_resident, reserved_dirty, dirty_pages;
unsigned frame_count;
SpinLock index_lock;
constexpr unsigned index_shards = 16;

struct alignas(64) Shard {
    SpinLock lock;
} shards[index_shards];

// Membership transitions take the coordinator, then affected shards in order.
// Full-pool operations select all shards; exact-range retirement selects only
// the buckets it can change. Shard-only hits/unpins never take the coordinator.
struct IndexGuard {
    x86::IrqState flags = x86::irq_save();
    unsigned mask;

    IndexGuard(SpinLock&, unsigned selected = (1u << index_shards) - 1) : mask(selected) {
        index_lock.lock();
        for (auto bits = mask; bits; bits &= bits - 1)
            shards[__builtin_ctz(bits)].lock.lock();
    }

    ~IndexGuard() {
        for (auto bits = mask; bits;) {
            const auto index = 31u - unsigned(__builtin_clz(bits));
            shards[index].lock.unlock();
            bits &= ~(1u << index);
        }
        index_lock.unlock();
        x86::irq_restore(flags);
    }
};

uint64_t next_identity = 1, refaults = 0, evictions = 0, shard_hits = 0;

struct Ghost {
    uint64_t identity = 0, page = 0;
} ghosts[4096];

unsigned hand;
Counters activity{};
#if TUNIX_SELF_TESTS
bool fail_frame_allocation;
bool fail_descriptor_allocation;
#endif

void bump(uint64_t& value) {
    __atomic_add_fetch(&value, uint64_t(1), __ATOMIC_RELAXED);
}

// Keep lookup chains short as the descriptor pool grows. Shards own disjoint
// bucket sets; increasing residency must not turn each hit into a long scan.
constexpr unsigned bucket_count = 4096;
Entry* boot_buckets[bucket_count]{};

struct BucketSegment {
    Entry* head[512]{};
};

BucketSegment** bucket_segments;
unsigned bucket_segments_count;
unsigned published_buckets = bucket_count;

unsigned bucket(const Object* object, uint64_t page) {
    auto value = (uintptr_t(object) >> 4) ^ page;
    value ^= value >> 33;
    value *= 0xff51afd7ed558ccdull;
    return unsigned(value ^ (value >> 33));
}

Entry*& bucket_slot(unsigned slot) {
    return slot < bucket_count ? boot_buckets[slot] : bucket_segments[slot / 512]->head[slot % 512];
}

// Linear hashing splits one chain at a time. Old and new buckets have the
// same shard; a reader needs only that shard while choosing and using its head.
Entry*& head(unsigned hash) {
    const auto count = __atomic_load_n(&published_buckets, __ATOMIC_ACQUIRE);
    const auto base = 1u << (31 - __builtin_clz(count));
    const auto slot = hash & (base - 1);
    return bucket_slot(slot < count - base ? hash & (2 * base - 1) : slot);
}

void grow_index(unsigned pages) { // pool_growth held, allocation outside IRQ exclusion
    const auto target = pages / 4;
    if (target <= published_buckets)
        return;
    if (!bucket_segments) {
        const auto managed = memory::pages.managed_pages();
        const auto limit = managed < maximum_capacity ? managed : maximum_capacity;
        bucket_segments_count = unsigned((limit / 4 + 511) / 512);
        bucket_segments = static_cast<BucketSegment**>(
            memory::allocate_zeroed(bucket_segments_count, sizeof(BucketSegment*)));
        if (!bucket_segments)
            return;
    }
    while (published_buckets < target) {
        const auto next = published_buckets;
        if (next / 512 >= bucket_segments_count)
            return;
        auto*& segment = bucket_segments[next / 512];
        if (!segment) {
            segment =
                static_cast<BucketSegment*>(memory::allocate_zeroed(1, sizeof(BucketSegment)));
            if (!segment)
                return; // Existing buckets still index every page.
        }
        const auto base = 1u << (31 - __builtin_clz(next));
        LockedIrq guard(shards[next % index_shards].lock);
        auto** at = &bucket_slot(next - base);
        auto& added = bucket_slot(next);
        while (*at) {
            auto* e = *at;
            if (bucket(e->object, e->page) & base) {
                *at = e->next;
                e->next = added;
                added = e;
            } else {
                at = &e->next;
            }
        }
        __atomic_store_n(&published_buckets, next + 1, __ATOMIC_RELEASE);
    }
}

// Retired descriptors can retain real RAM. Reuse their resident-list
// links while they have no object. Only the index coordinator changes this list.
Entry* reusable = nullptr;

void remove(Entry& entry) { // index_lock held
    if (entry.object) {
        auto** link = &head(bucket(entry.object, entry.page));
        while (*link != &entry) {
            if (!*link)
                debug::panic("cache", "missing indexed page");
            link = &(*link)->next;
        }
        *link = entry.next;
        entry.next = nullptr;
        if (entry.object->kind == Kind::data)
            --data_resident;
    }
    auto& first = entry.object ? entry.object->resident_head : reusable;
    if (entry.previous_resident)
        entry.previous_resident->next_resident = entry.next_resident;
    else if (first == &entry)
        first = entry.next_resident;
    if (entry.next_resident)
        entry.next_resident->previous_resident = entry.previous_resident;
    entry.previous_resident = entry.next_resident = nullptr;
}

// The old key and any dirty version are retired. A canceled read can still
// hold its completion pin. Selection and reclaim both wait for its release.
void retire_entry(Entry& entry) {
    remove(entry);
    entry.object = nullptr;
    entry.initialized = false;
    if (entry.frame) {
        entry.next_resident = reusable;
        if (reusable)
            reusable->previous_resident = &entry;
        reusable = &entry;
    }
}

bool dirty(const Entry& entry) {
    return __atomic_load_n(&entry.dirty, __ATOMIC_ACQUIRE);
}

Object* dirty_devices = nullptr;
Object* dirty_devices_tail = nullptr;

Object& device(Object& object) {
    return object.budget_parent ? *object.budget_parent : object;
}

void append_device(Object& d) { // index_lock; caller removed any previous link.
    d.device_previous = dirty_devices_tail;
    d.device_next = nullptr;
    if (dirty_devices_tail)
        dirty_devices_tail->device_next = &d;
    else
        dirty_devices = &d;
    dirty_devices_tail = &d;
}

void remove_device(Object& d) {
    if (d.device_previous)
        d.device_previous->device_next = d.device_next;
    else
        dirty_devices = d.device_next;
    if (d.device_next)
        d.device_next->device_previous = d.device_previous;
    else
        dirty_devices_tail = d.device_previous;
    d.device_previous = d.device_next = nullptr;
}

void append_member(Object& object) {
    auto& d = device(object);
    object.member_previous = d.members_tail;
    object.member_next = nullptr;
    if (d.members_tail)
        d.members_tail->member_next = &object;
    else
        d.members_head = &object;
    d.members_tail = &object;
}

void remove_member(Object& object) {
    auto& d = device(object);
    if (object.member_previous)
        object.member_previous->member_next = object.member_next;
    else
        d.members_head = object.member_next;
    if (object.member_next)
        object.member_next->member_previous = object.member_previous;
    else
        d.members_tail = object.member_previous;
    object.member_previous = object.member_next = nullptr;
}

// The device list combines mounts for background I/O. A foreground allocator
// can only help its own mount while holding that domain. Track that subset at
// the existing clean/dirty transitions to avoid a scan of every cached inode.
void join_local_dirty(Object& object) {
    if (!object.local_dirty)
        return;
    auto*& first = object.local_dirty->first;
    if (!first) {
        first = object.local_next = object.local_previous = &object;
        return;
    }
    object.local_next = first;
    object.local_previous = first->local_previous;
    first->local_previous->local_next = &object;
    first->local_previous = &object;
}

void leave_local_dirty(Object& object) {
    if (!object.local_dirty)
        return;
    auto*& first = object.local_dirty->first;
    if (first == &object)
        first = object.local_next == &object ? nullptr : object.local_next;
    object.local_previous->local_next = object.local_next;
    object.local_next->local_previous = object.local_previous;
    object.local_next = object.local_previous = nullptr;
}

void mark_dirty(Entry& entry) { // index_lock; contents owner advances version first.
    auto& object = *entry.object;
    if (!object.dirty_pages) {
        auto& d = device(object);
        if (!d.members_head)
            append_device(d);
        append_member(object);
        join_local_dirty(object);
    }
    entry.dirty_since = clock::now();
    entry.dirty_previous = object.dirty_tail;
    entry.dirty_next = nullptr;
    if (object.dirty_tail)
        object.dirty_tail->dirty_next = &entry;
    else
        object.dirty_head = &entry;
    object.dirty_tail = &entry;
    ++dirty_pages;
    ++object.dirty_pages;
    if (object.budget_parent)
        ++object.budget_parent->descendant_dirty;
    __atomic_store_n(&entry.dirty, true, __ATOMIC_RELEASE);
}

void clean(Entry& entry) { // Version-matched completion/fence, or proven ownership retirement.
    auto& object = *entry.object;
    if (entry.dirty_previous)
        entry.dirty_previous->dirty_next = entry.dirty_next;
    else
        object.dirty_head = entry.dirty_next;
    if (entry.dirty_next)
        entry.dirty_next->dirty_previous = entry.dirty_previous;
    else
        object.dirty_tail = entry.dirty_previous;
    entry.dirty_previous = entry.dirty_next = nullptr;
    --dirty_pages;
    --object.dirty_pages;
    if (object.budget_parent)
        --object.budget_parent->descendant_dirty;
    if (!object.dirty_pages) {
        auto& d = device(object);
        remove_member(object);
        leave_local_dirty(object);
        if (!d.members_head)
            remove_device(d);
    }
    __atomic_store_n(&entry.dirty, false, __ATOMIC_RELEASE);
}

long failure(const Object& object) {
    return __atomic_load_n(&object.failure, __ATOMIC_ACQUIRE);
}

void unpin(Entry& entry) {
    LockedIrq guard(shards[bucket(entry.object, entry.page) % index_shards].lock);
    if (!entry.pins)
        debug::panic("cache", "page pin underflow");
    --entry.pins;
}

// Pins retain descriptor identity while contents locks are released. Drop a
// bounded group under only its affected shards; no backend callback or reference
// destruction may occur inside this index transition.
void unpin_entries(Entry* const* selected, unsigned count) {
    const auto maximum = unsigned(tuning::get(tuning::io_completion_pages));
    if (maximum == 1) {
        for (unsigned i = 0; i < count; ++i)
            if (selected[i])
                unpin(*selected[i]);
        return;
    }
    for (unsigned first = 0; first < count;) {
        const auto n = count - first < maximum ? count - first : maximum;
        unsigned mask = 0;
        for (unsigned i = first; i < first + n; ++i)
            if (auto* e = selected[i])
                mask |= 1u << (bucket(e->object, e->page) % index_shards);
        {
            IndexGuard guard(index_lock, mask);
            for (unsigned i = first; i < first + n; ++i)
                if (auto* e = selected[i]) {
                    if (!e->pins)
                        debug::panic("cache", "completion pin underflow");
                    --e->pins;
                }
        }
        first += n;
    }
}

void fail(Object& object, long error) {
    long expected = 0;
    const auto reported = error < 0 ? error : -TU_EIO;
    if (__atomic_compare_exchange_n(&object.failure, &expected, reported, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE))
        object.errors.record(reported);
}
}

Object* next_dirty(DirtySet& set) {
    LockedIrq guard(index_lock);
    auto* result = set.first;
    if (result)
        set.first = result->local_next;
    return result;
}

void retain(Object& object) {
    auto old = __atomic_load_n(&object.references, __ATOMIC_RELAXED);
    do {
        if (!old || old == UINT32_MAX)
            debug::panic("cache", "invalid backing pin");
    } while (!__atomic_compare_exchange_n(&object.references, &old, old + 1, false,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

void release(Object* object) {
    if (!object)
        return;
    const auto old = __atomic_fetch_sub(&object->references, 1u, __ATOMIC_ACQ_REL);
    if (!old)
        debug::panic("cache", "backing reference underflow");
    if (old == 1) {
        if (!object->destroy)
            debug::panic("cache", "backing lost initial owner");
        object->destroy(object);
    }
}

// Coordinator and all shards held. No allocation, contents wait or destruction.
static long select_entry(Object& object, uint64_t page, Entry*& selected, Object*& retired,
                         uint64_t owner, unsigned& scans, unsigned& cursor, bool continuing) {
    if (object.exclusive != owner)
        return -TU_EBUSY;
    for (auto* entry = head(bucket(&object, page)); entry; entry = entry->next) {
        if (entry->object == &object && entry->page == page) {
            if (entry->pins == UINT32_MAX)
                return -TU_EAGAIN;
            entry->hot |= entry->referenced;
            entry->referenced = true;
            bump(activity.hits);
            selected = entry;
            ++entry->pins;
            break;
        }
    }
    if (!selected) {
        if (!continuing) {
            bump(activity.misses);
            cursor = hand;
        }
        while (scans) {
            --scans;
            // Namespace churn and unlink can retire entire files. Prefer their
            // already-backed descriptors before growing another working set.
            // A concurrent shrink fences new admissions below selection_limit.
            const bool reuse = reusable && !reusable->pins && reusable->slot < selection_limit &&
                               (object.kind != Kind::data ||
                                data_resident < page_budget - metadata_reserve);
            const auto slot = reuse ? reusable->slot : cursor % selection_limit;
            if (!reuse)
                cursor = slot + 1;
            auto& entry = entries[slot];
            if (object.kind == Kind::data && slot < metadata_reserve)
                continue;
            if (entry.pins || dirty(entry) ||
                (entry.object && (entry.object->managed || failure(*entry.object))))
                continue;
            // At the data ceiling, replace another data page only. Neither
            // free nor metadata slots can consume the progress reserve.
            if (object.kind == Kind::data && data_resident >= page_budget - metadata_reserve &&
                (!entry.object || entry.object->kind != Kind::data))
                continue;
            if (entry.object && entry.referenced) {
                entry.referenced = false;
                continue; // Second chance; a sequential scan cannot instantly evict a hit.
            }
            if (entry.object && entry.hot) {
                entry.hot = false;
                continue;
            }
            entry.slot = slot;
            if (entry.object) {
                ghosts[(entry.object->identity ^ entry.page) % 4096] = {entry.object->identity,
                                                                        entry.page};
                bump(evictions);
            }
            if (!object.identity) {
                if (next_identity == UINT64_MAX)
                    return -TU_EOVERFLOW;
                object.identity = next_identity++;
            }
            selected = &entry;
            entry.hot = false;
            auto& ghost = ghosts[(object.identity ^ page) % 4096];
            if (ghost.identity == object.identity && ghost.page == page) {
                entry.hot = true;
                ghost = {};
                bump(refaults);
            }
            if (!reuse)
                hand = (slot + 1) % page_budget;
            entry.referenced = true;
            retired = entry.object;
            remove(entry);
            retain(object); // Atomic only; no backend callback under index lock.
            entry.object = &object;
            entry.next_resident = object.resident_head;
            if (entry.next_resident)
                entry.next_resident->previous_resident = &entry;
            object.resident_head = &entry;
            if (object.kind == Kind::data)
                ++data_resident;
            entry.page = page;
            entry.pins = 1;
            entry.initialized = false;
            entry.version = 0;
            const auto key = bucket(&object, page);
            entry.next = head(key);
            head(key) = &entry;
            break;
        }
    }
    return 0;
}

// Consumes the selection pin on failure; success retains a contents lock.
static long lock_storage(Object& object, Entry* selected, bool resident_only) {
    if (!selected->contents.lock()) {
        unpin(*selected);
        return -TU_EINTR;
    }
    long error = failure(object);
    if (!error && !selected->bytes && resident_only)
        error = -TU_EAGAIN;
    if (!error && !selected->bytes) {
        const auto slot = selected->slot;
        uint64_t frame = 0;
        if (slot >= metadata_reserve) {
#if TUNIX_SELF_TESTS
            if (!__atomic_exchange_n(&fail_frame_allocation, false, __ATOMIC_RELAXED))
#endif
                frame = memory::pages.allocate();
        }
        auto* bytes = slot < metadata_reserve
                          ? emergency[slot]
                          : static_cast<uint8_t*>(memory::physical_pointer({frame}));
        if (slot >= metadata_reserve && (!frame || !bytes)) {
            if (frame && !memory::pages.release(frame))
                debug::panic("cache", "allocation rollback lost frame");
            bump(activity.pressure);
            error = -TU_ENOMEM;
        } else {
            IndexGuard guard(index_lock);
            selected->frame = frame;
            if (frame)
                __atomic_add_fetch(&frame_count, 1u, __ATOMIC_RELAXED);
            selected->bytes = bytes;
        }
    }
    if (error) {
        selected->contents.unlock();
        unpin(*selected);
        return error < 0 ? error : -TU_EIO;
    }
    return 0;
}

// Select a bounded index batch, returning pins for its admitted prefix. This
// shares exactly the single-page clock/replacement policy and scan budget.
static long select_entries(Object& object, uint64_t first, const uint64_t* pages, Entry** selected,
                           unsigned count, unsigned& used, uint64_t owner) {
    Object* retired[io_pages]{};
    long error = 0;
    used = 0;
    if (!object.read || !count || count > io_pages ||
        (!pages && (first > UINT64_MAX / page_size || count - 1 > UINT64_MAX / page_size - first)))
        return -TU_EINVAL;
    // Revalidate membership and epoch between bounded IRQ-off slices. No
    // unpinned entry pointer survives a slice; the clock cursor is numeric.
    // A fast device can fill a provisioning window between two daemon turns.
    // Let the allocating thread grow it while spare memory is available.
    grow_for_demand();
    uint64_t remaining = uint64_t(budget()) * 3;
    unsigned cursor = 0;
    bool continuing = false;
    while (used < count && !error) {
        constexpr unsigned scan_slice = 64;
        const unsigned allowance = remaining < scan_slice ? unsigned(remaining) : scan_slice;
        unsigned scans = allowance;
        {
            IndexGuard guard(index_lock);
            while (used < count) {
                error = select_entry(object, pages ? pages[used] : first + used, selected[used],
                                     retired[used], owner, scans, cursor, continuing);
                if (error || !selected[used])
                    break;
                ++used;
                continuing = false;
            }
        }
        remaining -= allowance - scans;
        if (!error && used < count) {
            if (!remaining) {
                bump(activity.pressure);
                error = -TU_EAGAIN;
            }
            continuing = true;
        }
    }
    for (auto* object : retired)
        release(object);
    return error;
}

static long prepare(Object& object, uint64_t page, Entry*& output, uint64_t owner,
                    bool resident_only = false) {
    if (output || !object.read || page > UINT64_MAX / page_size)
        return -TU_EINVAL;
    if (const auto error = failure(object))
        return error;
    Entry* selected = nullptr;
    {
        LockedIrq guard(shards[bucket(&object, page) % index_shards].lock);
        if (__atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE) != owner)
            return -TU_EBUSY;
        for (auto* entry = head(bucket(&object, page)); entry; entry = entry->next)
            if (entry->object == &object && entry->page == page) {
                if (entry->pins == UINT32_MAX)
                    return -TU_EAGAIN;
                entry->hot |= entry->referenced;
                entry->referenced = true;
                ++entry->pins;
                selected = entry;
                bump(activity.hits);
                bump(shard_hits);
                break;
            }
    }
    if (!selected && resident_only)
        return -TU_EAGAIN;
    if (!selected) {
        unsigned used;
        if (auto error = select_entries(object, page, nullptr, &selected, 1, used, owner))
            return error;
    }
    if (auto error = lock_storage(object, selected, resident_only))
        return error;
    output = selected;
    return 0;
}

long acquire_resident(Object& object, uint64_t page, Lease& output, uint64_t owner) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::cache_acquire, 4096);
    if (output)
        return -TU_EINVAL;
    Entry* selected = nullptr;
    if (auto error = prepare(object, page, selected, owner, true))
        return error;
    if (!selected->initialized) {
        selected->contents.unlock();
        unpin(*selected);
        return -TU_EAGAIN;
    }
    output.entry_ = selected;
    return 0;
}

long acquire(Object& object, uint64_t page, Lease& output, uint64_t owner) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::cache_acquire, 4096);
    if (output)
        return -TU_EINVAL;
    Entry* selected = nullptr;
    if (auto error = prepare(object, page, selected, owner))
        return error;
    long error = failure(object);
    if (!error && !selected->initialized) {
        bump(activity.fills);
        bump(activity.read_requests);
        error = object.read(object.context, page, selected->bytes);
        if (error)
            bump(activity.fill_errors);
        selected->initialized = !error;
    }
    if (!error)
        error = failure(object);
    if (error) {
        selected->contents.unlock();
        unpin(*selected);
        return error < 0 ? error : -TU_EIO;
    }
    output.entry_ = selected;
    return 0;
}

// Internal multi-page users acquire contents in increasing backing-page order.
// Public leases remain single-page: callers must not nest acquire or range I/O.
static long fill_range(Object& object, uint64_t first, unsigned count, uint64_t owner) {
    Entry* batch[io_pages]{};
    void* buffers[io_pages]{};
    unsigned selected = 0, prepared = 0;
    long error = failure(object);
    if (!error)
        error = select_entries(object, first, nullptr, batch, count, selected, owner);
    for (unsigned i = 0; i < selected; ++i) {
        if (error) {
            unpin(*batch[i]);
            continue;
        }
        error = lock_storage(object, batch[i], false);
        if (!error)
            ++prepared;
    }
    for (unsigned i = 0; i < prepared && !error;) {
        if (batch[i]->initialized) {
            ++i;
            continue;
        }
        unsigned n = 0;
        while (i + n < prepared && !batch[i + n]->initialized) {
            buffers[n] = batch[i + n]->bytes;
            bump(activity.fills);
            ++n;
        }
        bump(activity.read_requests);
        error = object.read_pages(object.context, first + i, buffers, n);
        for (unsigned j = 0; j < n; ++j) {
            batch[i + j]->initialized = !error;
            if (error)
                bump(activity.fill_errors);
        }
        i += n;
    }
    for (unsigned i = prepared; i; --i) {
        batch[i - 1]->contents.unlock();
        unpin(*batch[i - 1]);
    }
    return error;
}

ReplacementPin::~ReplacementPin() {
    reset();
}

void ReplacementPin::reset() {
    if (entry_) {
        auto* entry = static_cast<Entry*>(entry_);
        entry_ = nullptr;
        unpin(*entry);
    }
}

ReadBatch::~ReadBatch() {
    if (count_)
        debug::panic("cache", "live read batch destroyed");
}

long ReadBatch::prepare(Object& object, uint64_t first, unsigned count) {
    if (count_ || !object.managed)
        return -TU_EINVAL;
    unsigned selected = 0;
    auto error = select_entries(object, first, nullptr, entries_, count, selected, 0);
    count_ = selected;
    for (unsigned i = 0; i < selected && !error; ++i) {
        error = lock_storage(object, entries_[i], false);
        if (error) {
            entries_[i] = nullptr; // lock_storage consumed this pin.
            break;
        }
        if (entries_[i]->initialized)
            error = -TU_EAGAIN;
        entries_[i]->contents.unlock();
    }
    if (error)
        finish(false);
    return error;
}

bool ReadBatch::lock() {
    if (!count_ || locked_)
        return false;
    bool valid = true;
    for (; locked_ < count_; ++locked_) {
        auto* entry = entries_[locked_];
        if (!entry)
            continue;
        if (!entry->contents.lock())
            debug::panic("cache", "cannot collect read batch");
        valid &= !entry->initialized && !failure(*entry->object);
    }
    return valid;
}

void* ReadBatch::data(unsigned index) const {
    return index < count_ && entries_[index] ? entries_[index]->bytes : nullptr;
}

void ReadBatch::unlock() {
    while (locked_) {
        auto* entry = entries_[--locked_];
        if (entry)
            entry->contents.unlock();
    }
}

void ReadBatch::finish(bool publish) {
    if (!count_)
        return;
    if (!locked_)
        (void)lock();
    Object* retired[io_pages]{};
    {
        IndexGuard guard(index_lock);
        for (unsigned i = 0; i < count_; ++i) {
            auto* entry = entries_[i];
            if (!entry)
                continue;
            if (publish)
                entry->initialized = true;
            // Other canonical owners may have filled or published while the
            // request was in flight. Never erase their residency on cancellation.
            if (!entry->initialized && entry->pins == 1) {
                retired[i] = entry->object;
                retire_entry(*entry);
            }
        }
    }
    unlock();
    unpin_entries(entries_, count_);
    for (unsigned i = 0; i < count_; ++i) {
        entries_[i] = nullptr;
        release(retired[i]);
    }
    count_ = 0;
}

WritebackBatch::~WritebackBatch() {
    if (count_)
        debug::panic("cache", "live writeback snapshot destroyed");
}

uint64_t WritebackBatch::page(unsigned index) const {
    return index < count_ ? entries_[index]->page : UINT64_MAX;
}

long WritebackBatch::prepare(Object& object, void* snapshot, unsigned maximum_pages) {
    if (count_ || !snapshot || !maximum_pages || maximum_pages > maximum || !object.managed)
        return -TU_EINVAL;
    if (const auto error = failure(object))
        return error;
    object_ = &object;
    {
        IndexGuard guard(index_lock);
        for (auto* entry = object.dirty_head; entry && count_ < maximum_pages;
             entry = entry->dirty_next) {
            if (entry->write_pending || entry->pins == UINT32_MAX)
                continue;
            entry->write_pending = true;
            ++entry->pins;
            entries_[count_++] = entry;
        }
    }
    for (unsigned i = 1; i < count_; ++i) {
        auto* entry = entries_[i];
        unsigned j = i;
        while (j && entries_[j - 1]->page > entry->page) {
            entries_[j] = entries_[j - 1];
            --j;
        }
        entries_[j] = entry;
    }
    for (unsigned i = 0; i < count_; ++i) {
        auto& entry = *entries_[i];
        if (!entry.contents.lock()) {
            finish(-TU_EAGAIN);
            return -TU_EINTR;
        }
        versions_[i] = entry.version;
        x86::copy_ram(static_cast<uint8_t*>(snapshot) + i * page_size, entry.bytes, page_size);
        entry.contents.unlock();
    }
    if (!count_)
        object_ = nullptr;
    else {
        for (unsigned i = 0; i < count_; ++i)
            bump(activity.writes);
        bump(activity.write_requests);
        bump(activity.writeback_batches);
    }
    return count_ ? 0 : -TU_EAGAIN;
}

unsigned WritebackBatch::finish(long error) {
    unsigned completed = 0;
    if (error && error != -TU_EAGAIN && object_)
        fail(*object_, error);
    const auto maximum = unsigned(tuning::get(tuning::io_completion_pages));
    for (unsigned first = 0; first < count_;) {
        const auto n = count_ - first < maximum ? count_ - first : maximum;
        unsigned mask = 0;
        // prepare sorted the pinned entries. Ordered contents locks protect the
        // captured versions while one bounded index transition cleans the group.
        for (unsigned i = first; i < first + n; ++i) {
            auto& entry = *entries_[i];
            if (!entry.contents.lock())
                debug::panic("cache", "cannot retire writeback snapshot");
            mask |= 1u << (bucket(entry.object, entry.page) % index_shards);
        }
        {
            IndexGuard guard(index_lock, mask);
            for (unsigned i = first; i < first + n; ++i) {
                auto& entry = *entries_[i];
                if (!error && entry.version == versions_[i] && dirty(entry)) {
                    clean(entry);
                    ++completed;
                }
                entry.write_pending = false;
            }
        }
        for (unsigned i = first + n; i > first;)
            entries_[--i]->contents.unlock();
        // Keep pins through unlock: reclamation cannot recycle a locked entry.
        unpin_entries(entries_ + first, n);
        for (unsigned i = first; i < first + n; ++i)
            entries_[i] = nullptr;
        first += n;
    }
    object_ = nullptr;
    count_ = 0;
    return completed;
}

long prepare_replacements(Object& object, const uint64_t* pages, ReplacementPin* const* pins,
                          unsigned count) {
    if (!object.managed || object.kind != Kind::data || !object.read || !pages || !pins || !count ||
        count > io_pages)
        return -TU_EINVAL;
    for (unsigned i = 0; i < count; ++i) {
        if (!pins[i] || pins[i]->entry_ || pages[i] > UINT64_MAX / page_size)
            return -TU_EINVAL;
        for (unsigned j = 0; j < i; ++j)
            if (pages[j] == pages[i] || pins[j] == pins[i])
                return -TU_EINVAL;
    }
    if (auto error = failure(object))
        return error;
    Entry* selected[io_pages]{};
    unsigned used = 0;
    long error = select_entries(object, 0, pages, selected, count, used, 0);
    // Frame allocation and contents synchronization stay outside index admission.
    // On error every output stays empty; new clean entries remain indexed until
    // the owner cancels its prepared residency or a later operation reuses them.
    for (unsigned i = 0; i < used; ++i) {
        if (error) {
            unpin(*selected[i]);
            continue;
        }
        error = lock_storage(object, selected[i], false);
        if (!error) {
            pins[i]->entry_ = selected[i];
            selected[i]->contents.unlock();
        }
    }
    if (error)
        for (unsigned i = 0; i < count; ++i)
            pins[i]->reset();
    return error;
}

long publish_replacements(Object& object, ReplacementPin* const* pins, const void* const* input,
                          unsigned count) {
    storage_profile::Scope profile(storage_profile::Phase::cache_store, count * page_size);
    if (!pins || !input || !count || count > io_pages || !object.managed)
        return -TU_EINVAL;
    Entry* ordered[io_pages];
    for (unsigned i = 0; i < count; ++i) {
        auto* entry = pins[i] ? static_cast<Entry*>(pins[i]->entry_) : nullptr;
        if (!entry || entry->object != &object || !entry->bytes || !input[i])
            return -TU_EINVAL;
        unsigned at = i;
        while (at && ordered[at - 1]->page > entry->page) {
            ordered[at] = ordered[at - 1];
            --at;
        }
        if (at && ordered[at - 1] == entry)
            return -TU_EINVAL;
        ordered[at] = entry;
    }
    unsigned locked = 0;
    long error = 0;
    for (; locked < count; ++locked)
        if (!ordered[locked]->contents.lock()) {
            error = -TU_EINTR;
            break;
        }
    if (!error) {
        error = failure(object);
        if (!error && (!object.writable || !object.write ||
                       __atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE)))
            error = -TU_EROFS;
        for (unsigned i = 0; i < count && !error; ++i)
            if (ordered[i]->version == UINT64_MAX) {
                fail(object, -TU_EOVERFLOW);
                error = -TU_EOVERFLOW;
            }
    }
    if (!error) {
        {
            LockedIrq guard(index_lock);
            for (unsigned i = 0; i < count; ++i) {
                ++ordered[i]->version;
                if (!dirty(*ordered[i]))
                    mark_dirty(*ordered[i]);
            }
        }
        for (unsigned i = 0; i < count; ++i) {
            auto* entry = static_cast<Entry*>(pins[i]->entry_);
            x86::copy_ram(entry->bytes, input[i], page_size);
            entry->initialized = true;
        }
    }
    while (locked)
        ordered[--locked]->contents.unlock();
    return error;
}

void release_replacements(ReplacementPin* const* pins, unsigned count) {
    if (count > io_pages || (count && !pins))
        debug::panic("cache", "invalid replacement release batch");
    if (!count)
        return;
    unsigned mask = 0;
    for (unsigned i = 0; i < count; ++i)
        if (auto* entry = static_cast<Entry*>(pins[i]->entry_))
            mask |= 1u << (bucket(entry->object, entry->page) % index_shards);
    IndexGuard guard(index_lock, mask);
    for (unsigned i = 0; i < count; ++i)
        if (auto* entry = static_cast<Entry*>(pins[i]->entry_)) {
            if (!entry->pins)
                debug::panic("cache", "replacement pin underflow");
            --entry->pins;
            pins[i]->entry_ = nullptr;
        }
}

long store(Object& object, uint64_t offset, const void* input, size_t bytes, uint64_t owner) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::cache_store, bytes);
    if ((!input && bytes) || bytes > UINT64_MAX - offset)
        return -TU_EINVAL;
    const auto* source = static_cast<const uint8_t*>(input);
    while (bytes) {
        const auto within = size_t(offset % page_size);
        const auto amount = bytes < page_size - within ? bytes : page_size - within;
        Lease lease;
        if (!within && amount == page_size) {
            Entry* entry = nullptr;
            if (auto error = prepare(object, offset / page_size, entry, owner))
                return error;
            lease.entry_ = entry;
        } else if (auto error = acquire(object, offset / page_size, lease, owner))
            return error;
        auto* target = lease.writable();
        if (!target)
            return failure(object) ? failure(object) : -TU_EROFS;
        // Owned nonoverlapping kernel RAM, never a faultable userspace span.
        x86::copy_ram(target + within, source, amount);
        static_cast<Entry*>(lease.entry_)->initialized = true;
        source += amount;
        offset += amount;
        bytes -= amount;
    }
    return 0;
}

Lease::Lease(Lease&& other) : entry_(other.entry_) {
    other.entry_ = nullptr;
}

Lease& Lease::operator=(Lease&& other) {
    if (this != &other) {
        reset();
        entry_ = other.entry_;
        other.entry_ = nullptr;
    }
    return *this;
}

Lease::~Lease() {
    reset();
}

const uint8_t* Lease::data() const {
    return entry_ ? static_cast<Entry*>(entry_)->bytes : nullptr;
}

uint8_t* Lease::writable() {
    if (!entry_)
        return nullptr;
    auto& entry = *static_cast<Entry*>(entry_);
    if (!entry.object->writable || !entry.object->write || failure(*entry.object) ||
        __atomic_load_n(&entry.object->frozen, __ATOMIC_ACQUIRE))
        return nullptr;
    if (entry.version == UINT64_MAX) {
        fail(*entry.object, -TU_EOVERFLOW);
        return nullptr;
    }
    ++entry.version;
    if (!dirty(entry)) {
        LockedIrq guard(index_lock);
        if (!dirty(entry))
            mark_dirty(entry);
    }
    return entry.bytes;
}

void Lease::reset() {
    if (!entry_)
        return;
    auto& entry = *static_cast<Entry*>(entry_);
    entry_ = nullptr;
    entry.contents.unlock();
    unpin(entry);
}

FramePin::FramePin(FramePin&& other) : entry_(other.entry_) {
    other.entry_ = nullptr;
}

FramePin& FramePin::operator=(FramePin&& other) {
    if (this != &other) {
        reset();
        entry_ = other.entry_;
        other.entry_ = nullptr;
    }
    return *this;
}

FramePin::~FramePin() {
    reset();
}

void FramePin::reset() {
    if (entry_) {
        auto* entry = static_cast<Entry*>(entry_);
        entry_ = nullptr;
        unpin(*entry);
    }
}

uint64_t FramePin::physical() const {
    return entry_ ? static_cast<Entry*>(entry_)->frame : 0;
}

bool Lease::pin_frame(FramePin& pin) {
    if (!entry_ || pin.entry_)
        return false;
    auto& entry = *static_cast<Entry*>(entry_);
    if (entry.object->kind != Kind::data || !entry.frame || !entry.initialized)
        return false;
    pin.entry_ = entry_;
    entry_ = nullptr;
    entry.contents.unlock();
    return true;
}

bool has_dirty(Object& object, uint64_t first, unsigned count) {
    if (!count || count > capacity || first > UINT64_MAX / page_size ||
        count - 1 > UINT64_MAX / page_size - first)
        return true; // Invalid observations must not authorize skipping work.
    if (!__atomic_load_n(&object.dirty_pages, __ATOMIC_ACQUIRE))
        return false;
    unsigned mask = 0;
    for (unsigned i = 0; i < count; ++i)
        mask |= 1u << (bucket(&object, first + i) % index_shards);
    IndexGuard guard(index_lock, mask);
    for (unsigned i = 0; i < count; ++i)
        for (auto* entry = head(bucket(&object, first + i)); entry; entry = entry->next)
            if (entry->object == &object && entry->page == first + i && dirty(*entry))
                return true;
    return false;
}

long invalidate(Object& object, uint64_t first, uint64_t count, uint64_t owner,
                bool reset_predictor, bool abandon_dirty, bool wait_serialization,
                unsigned* removed) {
    if (removed)
        *removed = 0;
    if (abandon_dirty && !object.managed)
        return -TU_EINVAL;
    if (!count || first > UINT64_MAX / page_size || count - 1 > UINT64_MAX / page_size - first)
        return -TU_EINVAL;
    unsigned retired = 0;
    {
        if (!(wait_serialization ? object.publication.lock() : object.publication.try_lock()))
            return -TU_EBUSY;

        struct Unlock {
            thread::InodeRwLock& mutex;

            ~Unlock() {
                mutex.unlock();
            }
        } publication{object.publication};

        if (!(wait_serialization ? object.writeback.lock() : object.writeback.try_lock()))
            return -TU_EBUSY;

        struct WritebackUnlock {
            thread::Mutex& mutex;

            ~WritebackUnlock() {
                mutex.unlock();
            }
        } writeback{object.writeback};

        unsigned mask = (1u << index_shards) - 1;
        if (count <= 64) {
            mask = 0;
            for (unsigned i = 0; i < count; ++i)
                mask |= 1u << (bucket(&object, first + i) % index_shards);
        }
        IndexGuard guard(index_lock, mask);
        if (object.exclusive != owner || object.frozen || object.reserved_dirty)
            return -TU_EBUSY;
        if (const auto error = failure(object))
            return error;
        auto retire = [&](Entry& entry) {
            if (dirty(entry))
                clean(entry);
            retire_entry(entry);
            ++retired;
        };
        if (count <= 64) {
            // Alias retirement usually names one or two pages. Use the identity
            // index instead of rescanning the entire descriptor pool per fault.
            Entry* selected[64]{};
            for (unsigned i = 0; i < count; ++i)
                for (auto* e = head(bucket(&object, first + i)); e; e = e->next)
                    if (e->object == &object && e->page == first + i) {
                        if (e->pins || (!abandon_dirty && dirty(*e)))
                            return -TU_EBUSY;
                        selected[i] = e;
                        break;
                    }
            for (unsigned i = 0; i < count; ++i)
                if (selected[i])
                    retire(*selected[i]);
        } else {
            auto selected = [&](const Entry& entry) {
                return entry.object == &object && entry.page >= first && entry.page - first < count;
            };
            for (auto* e = object.resident_head; e; e = e->next_resident)
                if (selected(*e) && (e->pins || (!abandon_dirty && dirty(*e))))
                    return -TU_EBUSY;
            for (auto* e = object.resident_head; e;) {
                auto* next = e->next_resident;
                if (selected(*e))
                    retire(*e);
                e = next;
            }
        }
        if (reset_predictor)
            object.readahead = {};
    }
    if (removed)
        *removed = retired;
    while (retired--)
        release(&object);
    return 0;
}

static long flush_impl(Object& object, uint64_t owner, bool background, bool held = false,
                       uint64_t first = 0, uint64_t pages = UINT64_MAX / page_size + 1,
                       bool persist = true, unsigned maximum = UINT32_MAX,
                       unsigned* completed = nullptr) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::cache_flush, 0);
    if (!held && object.enter_flush)
        if (auto error = object.enter_flush(object.context, background))
            return error;

    struct ExternalUnlock {
        Object& object;
        bool held;

        ~ExternalUnlock() {
            if (!held && object.enter_flush && object.leave_flush)
                object.leave_flush(object.context);
        }
    } external{object, held};

    unsigned asynchronous_completed = 0;
    if (object.drain_async_write) {
        const auto error = object.drain_async_write(object.context, asynchronous_completed);
        if (completed)
            *completed = asynchronous_completed;
        if (error)
            return error;
    }

    if (background ? !object.publication.try_lock() : !object.publication.lock())
        return background ? -TU_EAGAIN : -TU_EINTR;

    struct PublishUnlock {
        Object& object;

        ~PublishUnlock() {
            object.publication.unlock();
        }
    } publication{object};

    if (background ? !object.writeback.try_lock() : !object.writeback.lock())
        return background ? -TU_EAGAIN : -TU_EINTR;

    struct Unlock {
        thread::Mutex& mutex;

        ~Unlock() {
            mutex.unlock();
        }
    } unlock{object.writeback};

    if (__atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE) != owner)
        return -TU_EBUSY;
    if (const auto error = failure(object))
        return error;
    if (__atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE))
        return -TU_EROFS;
    Entry* written[capacity]{};
    uint64_t versions[capacity]{};
    long error = 0;
    bool fenced = false;
    unsigned attempted = 0;
    const bool durability = persist || !object.completion_clean;
    Entry* cursor;
    Entry* last;
    {
        IndexGuard guard(index_lock);
        cursor = object.dirty_head;
        last = object.dirty_tail;
    }
    // Publication/writeback exclude retirement and other cleaners. Newly dirtied
    // pages append after last; they belong to a later completion, not this fence.
    const auto batch_limit = background ? unsigned(tuning::get(tuning::writeback_pages)) : capacity;
    const bool indexed_range = pages <= capacity;
    uint64_t range_cursor = 0;
    if (indexed_range)
        cursor = nullptr;
    while ((cursor || (indexed_range && range_cursor < pages)) && attempted < maximum) {
        unsigned count = 0;
        {
            IndexGuard guard(index_lock);
            // Small retirement/sync requests visit their identity buckets, not
            // every dirty page in a large file or on the physical medium.
            while (indexed_range && range_cursor < pages && count < batch_limit &&
                   count < maximum - attempted) {
                const auto page = first + range_cursor++;
                for (auto* entry = head(bucket(&object, page)); entry; entry = entry->next) {
                    if (entry->object != &object || entry->page != page || !dirty(*entry))
                        continue;
                    if (entry->pins == UINT32_MAX) {
                        error = -TU_EAGAIN;
                        break;
                    }
                    ++entry->pins;
                    written[count++] = entry;
                    break;
                }
                if (error)
                    break;
            }
            while (cursor && count < batch_limit && count < maximum - attempted) {
                auto& entry = *cursor;
                cursor = &entry == last ? nullptr : entry.dirty_next;
                if (entry.page < first || entry.page - first >= pages)
                    continue;
                if (entry.pins == UINT32_MAX) {
                    error = -TU_EAGAIN;
                    break;
                }
                ++entry.pins;
                written[count++] = &entry;
            }
        }
        // Sort the pinned snapshot, then merge only physically adjacent pages.
        // This is also the global contents-lock order for internal range I/O.
        for (unsigned i = 1; i < count; ++i) {
            auto* entry = written[i];
            unsigned j = i;
            while (j && written[j - 1]->page > entry->page) {
                written[j] = written[j - 1];
                --j;
            }
            written[j] = entry;
        }
        for (unsigned i = 0; i < count && !error;) {
            unsigned n = 1;
            const auto requested =
                object.max_write_pages ? object.max_write_pages : object.max_io_pages;
            const unsigned limit = requested < write_io_pages ? requested : write_io_pages;
            if (object.write_pages)
                while (n < limit && i + n < count && written[i + n]->page == written[i]->page + n)
                    ++n;
            const void* buffers[write_io_pages]{};
            unsigned locked = 0;
            for (; locked < n; ++locked) {
                auto& entry = *written[i + locked];
                if (!entry.contents.lock()) {
                    error = -TU_EINTR;
                    break;
                }
                versions[i + locked] = entry.version;
                buffers[locked] = entry.bytes;
            }
            if (!error)
                error = failure(object);
            if (!error) {
                for (unsigned j = 0; j < n; ++j)
                    bump(activity.writes); // Page attempts, not hardware command count.
                bump(activity.write_requests);
                error = object.write_pages
                            ? object.write_pages(object.context, written[i]->page, buffers, n)
                        : object.write ? object.write(object.context, written[i]->page, buffers[0])
                                       : -TU_EROFS;
            }
            while (locked)
                written[i + --locked]->contents.unlock();
            if (error && error != -TU_EAGAIN)
                fail(object, error);
            i += n;
        }
        // Device callbacks retain buffers/tickets through retirement. Background
        // completion can release dirty ownership without a persistence fence on
        // qualified backends. Explicit sync still fences, even with no pages.
        // Matching versions alone become clean; concurrent redirtying survives.
        if (!error && count)
            bump(activity.writeback_batches);
        if (!error && count && durability) {
            fenced = true;
            bump(activity.fences);
            error = object.flush ? object.flush(object.context) : object.writable ? -TU_ENOTSUP : 0;
            if (error && error != -TU_EAGAIN)
                fail(object, error);
        }
        for (unsigned i = 0; i < count; ++i) {
            auto& entry = *written[i];
            if (!error) {
                if (!entry.contents.lock()) {
                    error = -TU_EINTR;
                } else {
                    if (entry.version == versions[i]) {
                        LockedIrq guard(index_lock);
                        if (dirty(entry))
                            clean(entry);
                    }
                    entry.contents.unlock();
                }
            }
            unpin(entry);
        }
        attempted += count;
        if (completed)
            *completed = asynchronous_completed + attempted;
        if (error || background)
            break;
    }
    if (!error && !fenced && durability) {
        bump(activity.fences);
        error = object.flush ? object.flush(object.context) : object.writable ? -TU_ENOTSUP : 0;
        if (error && error != -TU_EAGAIN)
            fail(object, error);
    }
    return error < 0 ? error : error ? -TU_EIO : 0;
}

WritebackResult writeback(Object& object, unsigned maximum, uint64_t owner, bool held,
                          uint64_t first, uint64_t count) {
    WritebackResult result{};
    if (!maximum || !count || first > UINT64_MAX / page_size ||
        count - 1 > UINT64_MAX / page_size - first)
        return {-TU_EINVAL, 0};
    result.error =
        flush_impl(object, owner, false, held, first, count, false, maximum, &result.pages);
    return result;
}

long flush(Object& object, uint64_t owner) {
    return flush_impl(object, owner, false);
}

long fence(Object& object, uint64_t owner) {
    return flush_impl(object, owner, false, false, 0, UINT64_MAX / page_size + 1, true, 0);
}

long flush_held(Object& object, uint64_t owner) {
    return flush_impl(object, owner, false, true);
}

long flush_range(Object& object, uint64_t first, uint64_t count, uint64_t owner, bool held) {
    if (!count || first > UINT64_MAX / page_size || count - 1 > UINT64_MAX / page_size - first)
        return -TU_EINVAL;
    return flush_impl(object, owner, false, held, first, count);
}

long complete(const Dependency* dependencies, unsigned count) {
    if (!dependencies || !count || count > 16)
        return -TU_EINVAL;
    // Validate all descriptions before performing the first externally visible I/O.
    for (unsigned i = 0; i < count; ++i) {
        const auto& d = dependencies[i];
        if (!d.object || !d.count || d.first > UINT64_MAX / page_size ||
            d.count - 1 > UINT64_MAX / page_size - d.first)
            return -TU_EINVAL;
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto& d = dependencies[i];
        if (auto error = flush_range(*d.object, d.first, d.count, d.owner, d.held))
            return error;
    }
    return 0;
}

static DirtyLimits device_limits(unsigned budget) {
    return dirty_limits(budget, unsigned(tuning::get(tuning::dirty_percent)),
                        unsigned(tuning::get(tuning::dirty_background_percent)),
                        unsigned(tuning::get(tuning::dirty_device_pages)));
}

uint64_t dirty_delay(Object& object, unsigned reserve) {
    LockedIrq guard(index_lock);
    auto& d = device(object);
    const auto local =
        d.dirty_pages + d.descendant_dirty + d.reserved_dirty + d.descendant_reserved + reserve;
    return dirty_pause(local, device_limits(page_budget),
                       tuning::get(tuning::dirty_pause_us) * 1000);
}

long begin_shared_publication(Object& object, unsigned pages, unsigned& token, uint64_t owner) {
    if (!object.publication.lock_shared(token))
        return -TU_EINTR;
    long error = 0;
    {
        LockedIrq guard(index_lock);
        const auto limit = device_limits(page_budget).hard;
        auto& budget = device(object);
        if (failure(budget))
            error = failure(budget);
        else if (failure(object))
            error = failure(object);
        else if (object.exclusive != owner)
            error = -TU_EBUSY;
        else if (!object.writable || object.frozen)
            error = -TU_EROFS;
        else if (pages > limit)
            error = -TU_E2BIG;
        else if (budget.dirty_pages + budget.descendant_dirty + budget.reserved_dirty +
                         budget.descendant_reserved + pages >
                     limit ||
                 dirty_pages + reserved_dirty + pages > uint64_t(page_budget) * 3 / 4)
            error = -TU_EAGAIN;
        else {
            object.reserved_dirty += pages;
            if (object.budget_parent)
                object.budget_parent->descendant_reserved += pages;
            reserved_dirty += pages;
        }
    }
    if (error)
        object.publication.unlock_shared(token);
    return error;
}

void end_shared_publication(Object& object, unsigned pages, unsigned token) {
    {
        LockedIrq guard(index_lock);
        if (object.reserved_dirty < pages || reserved_dirty < pages)
            debug::panic("cache", "publication credit underflow");
        object.reserved_dirty -= pages;
        if (object.budget_parent)
            object.budget_parent->descendant_reserved -= pages;
        reserved_dirty -= pages;
    }
    object.publication.unlock_shared(token);
}

long begin_publication(Object& object, unsigned pages, uint64_t owner) {
    // No VM/index/contents lock or lock needed by the backend may be held here.
    // Reserve headroom before publication; never recurse into writeback from a
    // page fault or while exposing an incompletely prepared filesystem edit.
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (!object.publication.lock())
            return -TU_EINTR;
        unsigned global = 0, local = 0, budget, limit;
        long error = 0;
        {
            LockedIrq guard(index_lock);
            budget = page_budget;
            limit = device_limits(budget).hard;
            auto& backing = device(object);
            if (failure(backing))
                error = failure(backing);
            else if (failure(object))
                error = failure(object);
            else if (object.exclusive != owner)
                error = -TU_EBUSY;
            else if (!object.writable || object.frozen)
                error = -TU_EROFS;
            global = reserved_dirty + dirty_pages;
            local = backing.dirty_pages + backing.descendant_dirty + backing.reserved_dirty +
                    backing.descendant_reserved;
            if (!error && pages <= limit && local + pages <= limit &&
                global + pages <= uint64_t(budget) * 3 / 4) {
                object.reserved_dirty = pages;
                if (object.budget_parent)
                    object.budget_parent->descendant_reserved += pages;
                reserved_dirty += pages;
                return 0;
            }
        }
        object.publication.unlock();
        if (error)
            return error;
        if (pages > limit)
            return -TU_E2BIG;
        if (attempt)
            return -TU_EAGAIN;
        bump(activity.throttles);
        if (auto result =
                writeback(object, unsigned(tuning::get(tuning::writeback_pages)), owner).error)
            return result;
        // A bounded attempt at another backing's progress; never spin until
        // an unrelated poisoned or pinned object happens to become available.
        (void)writeback_step();
    }
    return -TU_EAGAIN;
}

void end_publication(Object& object) {
    {
        LockedIrq guard(index_lock);
        reserved_dirty -= object.reserved_dirty;
        if (object.budget_parent)
            object.budget_parent->descendant_reserved -= object.reserved_dirty;
        object.reserved_dirty = 0;
    }
    object.publication.unlock();
}

long freeze(Object& object) {
    // Admission never waits behind writeback, which may itself need a page held
    // by the caller or another filesystem preparation. Retry from thread context.
    if (!object.writeback.try_lock())
        return -TU_EBUSY;

    struct Unlock {
        thread::Mutex& mutex;

        ~Unlock() {
            mutex.unlock();
        }
    } unlock{object.writeback};

    if (__atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE))
        return -TU_EBUSY;
    if (const auto error = failure(object))
        return error;
    const auto owners = __atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE);
    if (owners == UINT32_MAX)
        return -TU_EAGAIN;
    if (owners) {
        IndexGuard guard(index_lock);
        __atomic_store_n(&object.frozen, owners + 1, __ATOMIC_RELEASE);
        return 0;
    }
    if (!!object.begin_read != !!object.end_read)
        return -TU_ENOTSUP;
    if (object.begin_read) {
        const auto error = object.begin_read(object.context);
        if (error)
            return error;
    }

    unsigned retired = 0;
    long error = 0;
    {
        IndexGuard guard(index_lock);
        // First check the entire identity; never partially invalidate on failure.
        if (object.reserved_dirty)
            error = -TU_EBUSY;
        for (auto* entry = object.resident_head; entry; entry = entry->next_resident)
            if (entry->pins || dirty(*entry)) {
                error = -TU_EBUSY;
                break;
            }
        if (const auto failed = failure(object))
            error = failed; // A retiring page owner may have failed since admission began.
        if (!error) {
            __atomic_store_n(&object.frozen, 1u, __ATOMIC_RELEASE);
            object.readahead = {};
            while (object.resident_head) {
                auto& entry = *object.resident_head;
                retire_entry(entry);
                ++retired;
            }
        }
    }
    // Drop cached references and roll back admission outside the index lock.
    for (unsigned i = 0; i < retired; ++i)
        release(&object);
    if (error && object.end_read)
        object.end_read(object.context);
    return error;
}

void thaw(Object& object) {
    if (!object.writeback.lock())
        debug::panic("cache", "invalid read lease release context");
    const auto owners = __atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE);
    if (!owners)
        debug::panic("cache", "read lease underflow");
    {
        IndexGuard guard(index_lock);
        __atomic_store_n(&object.frozen, owners - 1, __ATOMIC_RELEASE);
    }
    if (owners == 1 && object.end_read)
        object.end_read(object.context);
    object.writeback.unlock();
}

// The caller holds writeback. Cache pins make admission transactional: no page
// content owner can survive a successful epoch transition.
namespace {
long retire_clean(Object& object, uint64_t publish, bool releasing) {
    unsigned retired = 0;
    {
        IndexGuard guard(index_lock);
        if (const auto error = failure(object))
            return error;
        if (object.reserved_dirty)
            return -TU_EBUSY;
        for (auto* entry = object.resident_head; entry; entry = entry->next_resident)
            if (entry->pins || dirty(*entry))
                return -TU_EBUSY;
        if (!releasing)
            __atomic_store_n(&object.exclusive, publish, __ATOMIC_RELEASE);
        object.readahead = {};
        while (object.resident_head) {
            auto& entry = *object.resident_head;
            retire_entry(entry);
            ++retired;
        }
    }
    while (retired--)
        release(&object);
    return 0;
}
}

long claim(Object& object, uint64_t& owner) {
    if (!object.writeback.try_lock())
        return -TU_EBUSY;

    struct Unlock {
        thread::Mutex& m;

        ~Unlock() {
            m.unlock();
        }
    } unlock{object.writeback};

    if (object.exclusive || object.frozen)
        return -TU_EBUSY;
    if (!object.writable || !object.begin_write || !object.end_write)
        return -TU_ENOTSUP;
    {
        IndexGuard guard(index_lock);
        if (const auto error = failure(object))
            return error;
        if (object.reserved_dirty)
            return -TU_EBUSY;
        for (auto* entry = object.resident_head; entry; entry = entry->next_resident)
            if (entry->pins || dirty(*entry))
                return -TU_EBUSY;
        // Close cache admission BEFORE changing the backend owner. No callback
        // can race rollback or accidentally submit through a provisional owner.
        __atomic_store_n(&object.exclusive, UINT64_MAX, __ATOMIC_RELEASE);
    }
    uint64_t epoch = 0;
    auto error = object.begin_write(object.context, epoch);
    if (!error) {
        if (!epoch || epoch == UINT64_MAX)
            debug::panic("cache", "invalid write owner epoch");
        error = retire_clean(object, epoch, false);
        if (error && !object.end_write(object.context))
            debug::panic("cache", "write admission rollback");
    }
    if (error) {
        IndexGuard guard(index_lock);
        __atomic_store_n(&object.exclusive, uint64_t(0), __ATOMIC_RELEASE);
        return error;
    }
    owner = epoch;
    return 0;
}

long unclaim(Object& object, uint64_t owner, bool wait_writeback) {
    if (!(wait_writeback ? object.writeback.lock() : object.writeback.try_lock()))
        return -TU_EBUSY;

    struct Unlock {
        thread::Mutex& m;

        ~Unlock() {
            m.unlock();
        }
    } unlock{object.writeback};

    if (!owner || owner != object.exclusive)
        return -TU_EINVAL;
    if (auto error = retire_clean(object, owner, true))
        return error;
    if (!object.end_write(object.context))
        return -TU_EBUSY;
    {
        IndexGuard guard(index_lock);
        __atomic_store_n(&object.exclusive, uint64_t(0), __ATOMIC_RELEASE);
    }
    return 0;
}

void poison(Object& object, long error) {
    fail(object, error);
}

#if TUNIX_SELF_TESTS
void fail_next_descriptor_allocation() {
    __atomic_store_n(&fail_descriptor_allocation, true, __ATOMIC_RELAXED);
}

void fail_next_frame_allocation() {
    __atomic_store_n(&fail_frame_allocation, true, __ATOMIC_RELAXED);
}
#endif

unsigned budget() {
    return __atomic_load_n(&page_budget, __ATOMIC_ACQUIRE);
}

static long configure_locked(unsigned pages) {
    if (pages > capacity && !entries.directory) {
        const auto managed = memory::pages.managed_pages();
        const auto limit = managed < maximum_capacity ? managed : maximum_capacity;
        entries.leaves = unsigned((limit + uint64_t(chunk_size) * 512 - 1) / (chunk_size * 512));
        entries.directory =
            static_cast<Pool::Leaf**>(memory::allocate_zeroed(entries.leaves, sizeof(Pool::Leaf*)));
        if (!entries.directory)
            return -TU_ENOMEM;
    }
    if (pages > capacity && (pages - 1) / chunk_size / 512 >= entries.leaves)
        return -TU_ENOMEM;
    while (entries.allocated < pages) {
#if TUNIX_SELF_TESTS
        if (__atomic_exchange_n(&fail_descriptor_allocation, false, __ATOMIC_RELAXED))
            return -TU_ENOMEM;
#endif
        const auto chunk_index = entries.allocated / chunk_size;
        auto*& leaf = entries.directory[chunk_index / 512];
        if (!leaf) {
            leaf = static_cast<Pool::Leaf*>(memory::allocate_zeroed(1, sizeof(Pool::Leaf)));
            if (!leaf)
                return -TU_ENOMEM;
        }
        auto* storage = memory::allocate(sizeof(Entry) * chunk_size, alignof(Entry));
        if (!storage)
            return -TU_ENOMEM;
        auto* chunk = static_cast<Entry*>(storage);
        for (unsigned i = 0; i < chunk_size; ++i)
            new (&chunk[i]) Entry;
        IndexGuard guard(index_lock);
        leaf->chunks[chunk_index % 512] = chunk;
        __atomic_add_fetch(&entries.allocated, chunk_size, __ATOMIC_RELEASE);
    }
    grow_index(pages);
    {
        IndexGuard guard(index_lock);
        if (pages < page_budget && reserved_dirty)
            return -TU_EBUSY;
        selection_limit = pages;
    }
    // New admissions stay below the fence. A checked empty tail stays empty
    // while pool_growth serializes resizing; release IRQ exclusion between chunks.
    for (unsigned begin = pages; begin < entries.allocated;) {
        IndexGuard guard(index_lock);
        const auto n = entries.allocated - begin < 64 ? entries.allocated - begin : 64;
        for (unsigned i = 0; i < n; ++i) {
            auto& entry = entries[begin + i];
            if (entry.object || entry.pins || entry.frame) {
                selection_limit = page_budget;
                return -TU_EBUSY;
            }
        }
        begin += n;
    }
    {
        IndexGuard guard(index_lock);
        if (pages < page_budget && reserved_dirty) {
            selection_limit = page_budget;
            return -TU_EBUSY;
        }
        __atomic_store_n(&page_budget, pages, __ATOMIC_RELEASE);
        hand %= pages;
    }
    while (entries.allocated - pages >= chunk_size) {
        Entry* detached;
        {
            IndexGuard guard(index_lock);
            const auto start = entries.allocated - chunk_size;
            const auto k = start / chunk_size;
            auto& slot = entries.directory[k / 512]->chunks[k % 512];
            detached = slot;
            slot = nullptr;
            __atomic_store_n(&entries.allocated, start, __ATOMIC_RELEASE);
        }
        for (unsigned i = 0; i < chunk_size; ++i)
            detached[i].~Entry();
        memory::deallocate(detached);
    }
    return 0;
}

static long resize(unsigned pages, unsigned expected = 0) {
    if (pages < capacity || pages > maximum_capacity)
        return -TU_EINVAL;
    if (!pool_growth.lock())
        return -TU_EINTR;
    const auto error = !expected || expected == budget() ? configure_locked(pages) : -TU_EAGAIN;
    pool_growth.unlock();
    return error;
}

long configure(unsigned pages) {
    return resize(pages);
}

void grow_for_demand() {
    if (!__atomic_load_n(&automatic_growth, __ATOMIC_ACQUIRE))
        return;
    const auto current = budget();
    const auto frames = __atomic_load_n(&frame_count, __ATOMIC_RELAXED);
    if (uint64_t(frames) + current / 4 < current)
        return;
    const auto cap = unsigned(tuning::get(tuning::cache_max_pages));
    const auto target =
        pressure_budget(memory::pages.free_pages(), frames, current, cap ? cap : maximum_capacity,
                        unsigned(tuning::get(tuning::cache_free_pages)));
    if (target > current)
        (void)resize(target, current);
}

bool cold(Object& object, uint64_t page) {
    LockedIrq guard(shards[bucket(&object, page) % index_shards].lock);
    for (auto* entry = head(bucket(&object, page)); entry; entry = entry->next)
        if (entry->object == &object && entry->page == page) {
            // Managed owners may revoke file PTE pins. Active contents/frame
            // loans still refuse invalidate after that revocation.
            if (entry->pins && !object.managed)
                return false;
            if (entry->referenced) {
                entry->referenced = false;
                return false;
            }
            if (entry->hot) {
                entry->hot = false;
                return false;
            }
            return true;
        }
    return true;
}

void evicted(Object& object, uint64_t page) {
    LockedIrq guard(index_lock);
    ghosts[(object.identity ^ page) % 4096] = {object.identity, page};
    bump(evictions);
}

uint64_t metric(unsigned index) {
    switch (index) {
    case 0:
        return __atomic_load_n(&refaults, __ATOMIC_RELAXED);
    case 1:
        return __atomic_load_n(&evictions, __ATOMIC_RELAXED);
    case 2:
        return __atomic_load_n(&shard_hits, __ATOMIC_RELAXED);
    case 3:
        return __atomic_load_n(&entries.allocated, __ATOMIC_ACQUIRE);
    case 4:
        return __atomic_load_n(&frame_count, __ATOMIC_RELAXED);
    case 5: {
        LockedIrq guard(index_lock);
        return dirty_pages;
    }
    case 6:
        return __atomic_load_n(&activity.read_requests, __ATOMIC_RELAXED);
    case 7:
        return __atomic_load_n(&activity.write_requests, __ATOMIC_RELAXED);
    default:
        return 0;
    }
}

namespace {
struct ReadJob {
    Object* object = nullptr;
    uint64_t first = 0, owner = 0, generation = 0;
    unsigned count = 0;
};

ReadJob read_jobs[16]{};
unsigned read_cursor;
bool read_worker_started;
thread::Mutex read_gate;
thread::WaitQueue read_events;
unsigned read_pending;

enum class ReadPlan { automatic, sequential, requested_pages };

void schedule_read(Object& object, uint64_t start, uint64_t end, uint64_t limit, uint64_t owner,
                   ReadPlan request = ReadPlan::automatic) {
    const bool explicit_range = request == ReadPlan::requested_pages;
    const bool eager = request == ReadPlan::sequential;
    if (!explicit_range && object.observe_async_read &&
        object.observe_async_read(object.context, start, end, eager))
        return;
    if (start >= end || (!explicit_range && (start % page_size || end % page_size)))
        return; // Small inode/directory probes must not reset a file-data stream.
    const auto window = unsigned(tuning::get(tuning::readahead_pages));
    const auto maximum = object.max_io_pages < window ? object.max_io_pages : window;
    Readahead::Range plan;
    uint64_t generation;
    {
        LockedIrq guard(index_lock);
        plan = explicit_range ? Readahead::Range{start, unsigned(end - start < maximum
                                                                  ? end - start : maximum)}
                              : object.readahead.observe(start, end, limit, maximum, eager);
        if (!read_worker_started || !plan.pages || failure(object))
            return;
        for (const auto& job : read_jobs)
            if (job.object == &object)
                return;
        generation = object.read_generation;
    }
    // Demand admission precedes cache contents locks. A logical source can make
    // clean headroom here; the worker must never evict while holding read_gate.
    if (object.prepare_read_ahead && !object.prepare_read_ahead(object.context, plan.pages))
        return;
    const bool queued = [&]() {
        LockedIrq guard(index_lock);
        if (generation != object.read_generation || failure(object))
            return false;
        for (const auto& job : read_jobs)
            if (job.object == &object)
                return false;
        for (auto& job : read_jobs) {
            if (job.object)
                continue;
            retain(object);
            job = {&object, plan.first, owner, object.read_generation, plan.pages};
            if (!explicit_range)
                object.readahead.issued(plan);
            bump(activity.readahead_queued);
            __atomic_add_fetch(&read_pending, 1u, __ATOMIC_RELEASE);
            return true;
        }
        return false;
    }();
    if (queued)
        read_events.wake_one();
}
}

namespace {
Object* asynchronous_io[16]{};

void collect_asynchronous_io() {
    // Snapshot one retained source at a time. Its callback takes backend/domain
    // admission without waiting; no global cache lock spans provider execution.
    for (unsigned i = 0; i < 16; ++i) {
        Object* object;
        {
            LockedIrq guard(index_lock);
            object = asynchronous_io[i];
            if (object)
                retain(*object);
        }
        if (object) {
            if (object->collect_async_io)
                (void)object->collect_async_io(object->context);
            release(object);
        }
    }
}
}

bool track_io(Object& object) {
    LockedIrq guard(index_lock);
    for (auto* entry : asynchronous_io)
        if (entry == &object)
            return true;
    for (auto*& entry : asynchronous_io)
        if (!entry) {
            retain(object);
            entry = &object;
            return true;
        }
    return false;
}

void untrack_io(Object& object) {
    bool found = false;
    {
        LockedIrq guard(index_lock);
        for (auto*& entry : asynchronous_io)
            if (entry == &object) {
                entry = nullptr;
                found = true;
                break;
            }
    }
    if (found)
        release(&object);
}

void submitted_read(unsigned pages, bool speculative) {
    if (speculative)
        bump(activity.readahead_queued);
    bump(activity.read_requests);
    __atomic_add_fetch(&activity.fills, uint64_t(pages), __ATOMIC_RELAXED);
}

void completed_read(bool published, unsigned failed_pages) {
    if (published)
        bump(activity.readahead_completed);
    if (failed_pages)
        __atomic_add_fetch(&activity.fill_errors, uint64_t(failed_pages), __ATOMIC_RELAXED);
}

void observe_read(Object& object, uint64_t start, uint64_t end, uint64_t limit, uint64_t owner,
                  bool eager) {
    schedule_read(object, start, end, limit, owner,
                  eager ? ReadPlan::sequential : ReadPlan::automatic);
}

void request_read_ahead(Object& object, uint64_t first_page, uint64_t end_page) {
    schedule_read(object, first_page, end_page, 0, 0, ReadPlan::requested_pages);
}

void cancel_readahead(Object& object) {
    unsigned pins = 0;
    {
        LockedIrq guard(index_lock);
        if (object.read_generation == UINT64_MAX)
            fail(object, -TU_EOVERFLOW);
        else
            __atomic_add_fetch(&object.read_generation, uint64_t(1), __ATOMIC_RELEASE);
        object.readahead = {};
        for (auto& job : read_jobs)
            if (job.object == &object) {
                job = {};
                ++pins;
                __atomic_sub_fetch(&read_pending, 1u, __ATOMIC_RELEASE);
            }
    }
    while (pins--)
        release(&object);
}

bool prefetch(Object& object, uint64_t first, unsigned count, uint64_t owner) {
    if (!object.read_pages || !count || count > io_pages || count > object.max_io_pages ||
        first > UINT64_MAX / page_size - count)
        return false;
    const bool queued = [&]() {
        LockedIrq guard(index_lock);
        if (failure(object) || object.exclusive != owner ||
            (!owner && !object.frozen && !object.enter_read_ahead))
            return false;
        for (const auto& job : read_jobs)
            if (job.object == &object)
                return false;
        for (auto& job : read_jobs)
            if (!job.object) {
                retain(object);
                job = {&object, first, owner, object.read_generation, count};
                bump(activity.readahead_queued);
                __atomic_add_fetch(&read_pending, 1u, __ATOMIC_RELEASE);
                return true;
            }
        return false;
    }();
    if (queued)
        read_events.wake_one();
    return queued;
}

void drain_readahead(Object& object) {
    // Cancel under the queue lock, then synchronize with the active reader.
    // Callers exclude new reads on their view during retirement.
    if (!read_gate.lock())
        debug::panic("cache", "cannot drain read-ahead");
    unsigned pins = 0;
    {
        LockedIrq guard(index_lock);
        for (auto& job : read_jobs)
            if (job.object == &object) {
                job = {};
                __atomic_sub_fetch(&read_pending, 1u, __ATOMIC_RELEASE);
                ++pins;
            }
    }
    while (pins--)
        release(&object);
    read_gate.unlock();
}

bool readahead_step() {
    if (!read_gate.lock())
        return false;

    struct Unlock {
        ~Unlock() {
            read_gate.unlock();
        }
    } unlock;

    ReadJob job;
    {
        IndexGuard guard(index_lock);
        for (unsigned i = 0; i < 16; ++i) {
            auto& candidate = read_jobs[read_cursor++ % 16];
            if (!candidate.object)
                continue;
            job = candidate;
            candidate = {};
            __atomic_sub_fetch(&read_pending, 1u, __ATOMIC_RELEASE);
            break;
        }
    }
    if (!job.object)
        return false;
    // Acquire optional filesystem/lifecycle proof without waiting under read_gate.
    // A mutator may hold that proof while draining physical speculation.
    unsigned token = 0;
    auto& object = *job.object;
    const bool logical = object.enter_read_ahead;
    const bool admitted = !logical || !object.enter_read_ahead(object.context, job.generation,
                                                               job.first, job.count, token);
    if (admitted) {
        if (object.writeback.try_lock()) {
            if (job.generation == __atomic_load_n(&object.read_generation, __ATOMIC_ACQUIRE) &&
                (logical || job.owner || __atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE)))
                if (!fill_range(object, job.first, job.count, job.owner))
                    bump(activity.readahead_completed);
            object.writeback.unlock();
        }
        if (logical && object.leave_read_ahead)
            object.leave_read_ahead(object.context, token);
    }
    release(job.object);
    return true;
}

long warm(Object& object, uint64_t first, unsigned count, uint64_t owner) {
    if (!object.read_pages || !count || count > io_pages || count > object.max_io_pages ||
        first > UINT64_MAX / page_size - count)
        return -TU_EINVAL;
    return fill_range(object, first, count, owner);
}

long read(Object& object, uint64_t offset, void* output, size_t bytes, uint64_t owner,
          uint64_t extent_end) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::cache_read, bytes);
    if ((!output && bytes) || bytes > UINT64_MAX - offset)
        return -TU_EINVAL;
    const auto start = offset;
    const auto end = offset + bytes;
    auto* target = static_cast<uint8_t*>(output);
    uint64_t filled_end = 0;
    while (bytes) {
        const auto first = offset / page_size;
        if (object.read_pages && object.max_io_pages > 1 && first >= filled_end) {
            const auto remaining = (end - 1) / page_size - first + 1;
            const unsigned limit = object.max_io_pages < io_pages ? object.max_io_pages : io_pages;
            const auto n = unsigned(remaining < limit ? remaining : limit);
            if (n > 1) {
                // Read-ahead/ordinary credits are expendable. Demand falls back
                // to a single-page reserved request on admission pressure.
                const auto error = fill_range(object, first, n, owner);
                if (error && error != -TU_EAGAIN && error != -TU_ENOMEM)
                    return error;
            }
            filled_end = first + n;
        }
        Lease page;
        if (auto error = acquire(object, offset / page_size, page, owner))
            return error;
        const auto within = size_t(offset % page_size);
        const auto amount = bytes < page_size - within ? bytes : page_size - within;
        x86::copy_ram(target, page.data() + within, amount);
        target += amount;
        offset += amount;
        bytes -= amount;
    }
    if (extent_end && end <= extent_end && object.read_pages)
        schedule_read(object, start, end, extent_end, owner);
    return 0;
}

size_t reclaim(size_t maximum, bool age) {
    size_t count = 0, work = 0;
    static unsigned scan_cursor;
    const auto slots = __atomic_load_n(&entries.allocated, __ATOMIC_ACQUIRE);
    // Rotate between bounded owner batches so unreclaimable early entries do
    // not indefinitely prevent later owners from receiving a retirement attempt.
    const unsigned visited = maximum >= slots / 4 ? slots : unsigned(maximum * 4);
    const auto start = __atomic_fetch_add(&scan_cursor, visited, __ATOMIC_RELAXED) % slots;
    // Managed pages may have live PTE pins. Their owner revokes translations,
    // drains I/O and removes aliases before the normal frame scavenger runs.
    for (unsigned scanned = 0; scanned < visited; ++scanned) {
        const auto slot = unsigned((uint64_t(start) + scanned) % slots);
        if (work == maximum)
            break;
        Object* owner = nullptr;
        uint64_t page = 0;
        {
            IndexGuard guard(index_lock);
            if (slot >= entries.allocated)
                continue;
            auto& entry = entries[slot];
            if (entry.object && entry.object->reclaim_page && !failure(*entry.object)) {
                if (age && entry.referenced) {
                    entry.referenced = false;
                    continue;
                }
                if (age && entry.hot) {
                    entry.hot = false;
                    continue;
                }
                owner = entry.object;
                page = entry.page;
                retain(*owner);
            }
        }
        if (!owner)
            continue;
        ++work;
        if (owner->reclaim_page(owner->context, page, age)) {
            ++count;
            bump(activity.reclaimed);
        }
        release(owner);
    }
    // Releasing a managed page above can leave an unowned physical frame in
    // its slot. Give the frame scavenger its own bounded pass this turn.
    work = 0;
    for (unsigned scanned = 0; scanned < visited; ++scanned) {
        const auto slot = unsigned((uint64_t(start) + scanned) % slots);
        if (work == maximum)
            break;
        Object* retired;
        uint64_t frame;
        {
            IndexGuard guard(index_lock);
            if (slot >= entries.allocated)
                continue;
            auto& entry = entries[slot];
            if ((!entry.object && !entry.frame) || entry.pins || dirty(entry) ||
                (entry.object && (entry.object->managed || failure(*entry.object))))
                continue;
            if (age && entry.object && entry.referenced) {
                entry.referenced = false;
                continue;
            }
            if (age && entry.object && entry.hot) {
                entry.hot = false;
                continue;
            }
            retired = entry.object;
            frame = entry.frame;
            if (retired) {
                ghosts[(retired->identity ^ entry.page) % 4096] = {retired->identity, entry.page};
                bump(evictions);
            }
            remove(entry);
            entry.object = nullptr;
            entry.initialized = false;
            entry.frame = 0;
            if (frame)
                __atomic_sub_fetch(&frame_count, 1u, __ATOMIC_RELAXED);
            entry.bytes = nullptr;
        }
        ++work; // Orphan frames from epoch invalidation consume the same work budget.
        // A new admission may reuse the descriptor, but never this detached frame.
        if (frame && !memory::pages.release(frame))
            debug::panic("cache", "reclaim lost physical frame");
        release(retired);
        if (retired) {
            bump(activity.reclaimed);
            ++count;
        }
    }
    return count;
}

Counters counters() {
    return {__atomic_load_n(&activity.hits, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.misses, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.fills, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.fill_errors, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.writes, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.fences, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.reclaimed, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.pressure, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.read_requests, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.write_requests, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.readahead_queued, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.readahead_completed, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.writeback_batches, __ATOMIC_RELAXED),
            __atomic_load_n(&activity.throttles, __ATOMIC_RELAXED)};
}

unsigned backing_pages() {
    return __atomic_load_n(&frame_count, __ATOMIC_RELAXED);
}

Statistics statistics() {
    Statistics result{};
    result.budget = budget();
    for (unsigned at = 0; at < result.budget;) {
        IndexGuard guard(index_lock);
        if (at >= entries.allocated)
            break;
        const auto n = entries.allocated - at < 64 ? entries.allocated - at : 64;
        for (unsigned i = 0; i < n; ++i) {
            const auto& entry = entries[at++];
            result.frames += !!entry.frame;
            if (entry.object) {
                ++result.resident;
                result.pinned += !!entry.pins;
                result.dirty += dirty(entry);
                result.failed += !!failure(*entry.object);
            }
        }
    }
    return result;
}

bool writeback_step(bool pressure) {
    Object* selected = nullptr;
    Object* selected_device = nullptr;
    uint64_t owner = 0;
    const auto now = clock::now();
    const auto age = tuning::get(tuning::dirty_age_ms) * 1000000;
    {
        LockedIrq guard(index_lock);
        for (auto* d = dirty_devices; d && !selected; d = d->device_next) {
            if (d->background_busy || failure(*d))
                continue;
            const bool urgent = pressure || d->dirty_pages + d->descendant_dirty +
                                                    d->reserved_dirty + d->descendant_reserved >=
                                                device_limits(page_budget).background;
            for (auto* object = d->members_head; object; object = object->member_next) {
                if (failure(*object) || __atomic_load_n(&object->frozen, __ATOMIC_ACQUIRE))
                    continue;
                if (!urgent && now - object->dirty_head->dirty_since < age)
                    continue;
                owner = __atomic_load_n(&object->exclusive, __ATOMIC_ACQUIRE);
                if (owner == UINT64_MAX)
                    continue;
                selected = object;
                selected_device = d;
                retain(*selected);
                retain(*d);
                d->background_busy = true;
                break;
            }
        }
        if (selected) {
            // Rotate both levels before I/O: a busy or repeatedly redirtied file
            // cannot force the next device to wait behind its entire dirty set.
            remove_member(*selected);
            append_member(*selected);
            remove_device(*selected_device);
            append_device(*selected_device);
        }
    }
    if (!selected)
        return false;
    (void)flush_impl(*selected, owner, true, false, 0, UINT64_MAX / page_size + 1, false);
    {
        LockedIrq guard(index_lock);
        selected_device->background_busy = false;
    }
    release(selected);
    release(selected_device);
    return true;
}

void enable_demand_growth() {
    // Mounting a large root reads one or more allocation bitmaps per group.
    // It runs before the background worker and needs the same demand policy
    // as normal filesystem I/O. Bootstrap self-tests run with a fixed budget.
    if (memory::pages.free_pages() > tuning::get(tuning::cache_free_pages) + 1024)
        (void)configure(1024);
    __atomic_store_n(&automatic_growth, true, __ATOMIC_RELEASE);
}

bool start_writeback() {
    static bool started;
    if (started)
        return false;
    auto* worker = thread::create(
        [](void*) {
            for (;;) {
                const auto free = memory::pages.free_pages();
                const auto reserve = unsigned(tuning::get(tuning::cache_free_pages));
                const bool pressure = free < reserve;
                collect_asynchronous_io();
                (void)writeback_step(pressure);
                const auto sampled = budget();
                const auto cap = tuning::get(tuning::cache_max_pages);
                auto target =
                    pressure_budget(free, __atomic_load_n(&frame_count, __ATOMIC_RELAXED), sampled,
                                    cap ? unsigned(cap) : maximum_capacity, reserve);
                if (pressure && sampled > 2 * capacity &&
                    __atomic_load_n(&frame_count, __ATOMIC_RELAXED) < sampled / 2 &&
                    target > sampled * uint64_t(3) / 4)
                    target = unsigned(sampled * uint64_t(3) / 4);
                if (!pressure && target < sampled)
                    (void)reclaim(128, true);
                if (target != sampled)
                    (void)resize(target, sampled);
                thread::sleep_until(clock::now() + 10000000);
            }
        },
        nullptr);
    if (!worker)
        return false;
    thread::release(*worker);
    auto* reader = thread::create(
        [](void*) {
            for (;;) {
                if (!readahead_step())
                    (void)read_events.wait(
                        [](void*) { return __atomic_load_n(&read_pending, __ATOMIC_ACQUIRE) != 0; },
                        nullptr);
            }
        },
        nullptr);
    if (reader) {
        thread::release(*reader);
        IndexGuard guard(index_lock);
        read_worker_started = true;
    }
    started = true;
    return true;
}

}
