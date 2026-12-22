// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/storage_profile.hpp>
#include <kernel/folio.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/tuning.hpp>
#include <kernel/scratch.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/heap.hpp>
#include <kernel/cache_policy.hpp>
#include <new>
#include <kernel/file_cache.hpp>
#include <kernel/resident_page.hpp>
#include <kernel/vfs.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <kernel/wait.hpp>
#include <kernel/debug.hpp>
#include <kernel/virtual_memory.hpp>
#include <tunix/abi.h>

namespace kernel::cache {
namespace {
// Prepaid physical storage for the metadata progress reserve. Ordinary data
// cannot use these descriptors, even before the dynamic pool has grown.
alignas(4096) uint8_t emergency[metadata_reserve][page_size]{};
}

/** Stable descriptor shared by indexed residency, dirty lists and short pins.
 * Contents locks protect bytes/versions; index admission protects membership,
 * pin counts and pending-I/O state. A pin outlives every contents-lock holder,
 * so reclaim cannot recycle storage underneath a sleeping waiter or completion.
 */
struct Entry final : user::owned::Page {
    constexpr Entry() : Page(Origin::cache) {}

    Object* object = nullptr;
    user::workload::Controller* payer = nullptr;
    Entry *next_charge = nullptr, *previous_charge = nullptr; ///< Per-app clock, index lock.
    uint64_t page = 0;
    unsigned pins = 0;
    unsigned slot = 0;
    unsigned clock_slot = 0; ///< Storage for the dense replacement index, independent of this key.
    unsigned clock_position = 0; ///< Inverse index, valid only while the slot participates.
    bool initialized = false, dirty = false, overflow = false;
    bool referenced = false, hot = false;
    bool write_pending = false; ///< Protected by index; a WritebackBatch owns the pin.
    thread::Mutex contents;
    uint64_t version = 0;           ///< Writeback can clean only the version its snapshot captured.
    Entry* overflow_next = nullptr; ///< Intrusive fallback when a radix split cannot be funded.
    Entry* previous_resident = nullptr;
    Entry* next_resident = nullptr;
    Entry* dirty_previous = nullptr;
    Entry* dirty_next = nullptr;
    uint64_t dirty_since = 0;

    // lock_storage verifies an ordinary frame's direct map before publishing
    // its address. Derive the alias while pinned instead of storing it twice.
    uint8_t* data() const {
        if (physical)
            return reinterpret_cast<uint8_t*>(memory::direct_base + physical);
        return slot < metadata_reserve ? emergency[slot] : nullptr;
    }

    uint64_t index_key() const {
        return page;
    }
};

uint64_t WriteVector::page(unsigned i) const {
    return entries[i]->page;
}

const void* WriteVector::data(unsigned i) const {
    return entries[i]->data();
}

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
unsigned page_budget = capacity;
// A policy sample, never an allocation promise. Refresh outside the index
// lock so every short write need not read every allocator shard.
unsigned working_set = capacity;
unsigned selection_limit = capacity; // Fences the tail while configure checks for live pins.
unsigned data_resident, reserved_dirty, dirty_pages;
unsigned frame_count;
SpinLock index_lock;
using Index = PageIndex<Entry>;

struct alignas(64) Shard {
    SpinLock lock;
    Entry* overflow = nullptr;
} shards[index_shards];

// Membership transitions take the coordinator, then affected shards in order.
// Full-pool operations select all shards; exact-range retirement selects only
// the stripes it can change. Shard-only hits/unpins never take the coordinator.
struct IndexGuard {
    x86::IrqState flags = x86::irq_save();
    unsigned mask;
    // Member destruction follows unlock and IRQ restoration. Never free a
    // folded branch under an index spinlock.
    Index::Changes retired;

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

// File pages with VM aliases require owner-directed retirement. Walking
// those slots on every physical-cache miss turns sustained pressure into
// a complete RAM scan per request. Keep a dense clock of ordinary entries
// and vacancies under the index coordinator instead. The two index words
// live in the stable descriptors, so transitions cannot allocate or fail.
struct ReplacementClock {
    unsigned initialized = 0; ///< [initialized, selection_limit) is implicit free space.
    unsigned count = 0;
    unsigned hand = 0;

    void add(Entry& e) {
        e.clock_position = count;
        entries[count++].clock_slot = e.slot;
    }

    void erase(Entry& e) {
        const auto index = e.clock_position;
        if (index >= count || entries[index].clock_slot != e.slot)
            debug::panic("cache", "bad replacement membership");
        const auto last = entries[--count].clock_slot;
        entries[index].clock_slot = last;
        entries[last].clock_position = index;
    }

    uint64_t passes() const {
        const auto fresh = initialized < selection_limit ? selection_limit - initialized : 0;
        return 3 * (uint64_t(count) + fresh);
    }

    // Admit virgin descriptors lazily so growth never requires initializing
    // the entire new window with interrupts masked. Drain a shrink from its
    // high end, after fencing new users and proving the tail is empty.
    unsigned next() {
        if (initialized < selection_limit) {
            auto& e = entries[initialized];
            e.slot = initialized++;
            add(e);
            return e.slot;
        }
        if (!count)
            return UINT32_MAX;
        if (hand >= count)
            hand = 0;
        return entries[hand++].clock_slot;
    }
} replacement;

Counters activity{};
#if TUNIX_SELF_TESTS
unsigned fail_frame_countdown;

bool fail_frame() {
    auto count = __atomic_load_n(&fail_frame_countdown, __ATOMIC_RELAXED);
    while (count)
        if (__atomic_compare_exchange_n(&fail_frame_countdown, &count, count - 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return count == 1;
    return false;
}

bool fail_descriptor_allocation, fail_branch_allocation;
#endif

void bump(uint64_t& value) {
    __atomic_add_fetch(&value, uint64_t(1), __ATOMIC_RELAXED);
}

// Consecutive transfers share a radix leaf and a lock. Stripe independently
// of the file offset so unrelated files at the same offset can hit in parallel.
unsigned shard_for(const Object* object, uint64_t page) {
    return ((uintptr_t(object) >> 6) ^ (page / Index::leaf_pages)) % index_shards;
}

// Caller holds the key's shard. The emergency chain keeps the metadata
// reserve usable even if the heap cannot allocate another index branch.
Entry* find_entry(Object& object, uint64_t page, bool* split = nullptr) {
    const auto shard = shard_for(&object, page);
    if (auto* entry = object.pages[shard].find(page, split))
        return entry;
    for (auto* e = shards[shard].overflow; e; e = e->overflow_next)
        if (e->object == &object && e->page == page)
            return e;
    return nullptr;
}

// Retired descriptors can retain real RAM. Reuse their resident-list
// links while they have no object. Only the index coordinator changes this list.
Entry* reusable = nullptr;
unsigned reusable_frames = 0; ///< Retired, still backed. Index lock owns both counters and list.

// The first materializer owns the data page through rekey or eviction.
// Metadata and recovery reserves are system infrastructure. No cache hit,
// read alias or mapped PTE acquires a second memory charge.
void link_charge(Entry& entry, user::workload::Controller* payer) {
    entry.payer = payer;
    if (auto* set = user::workload::resident_set(payer)) {
        ++set->cache_count;
        auto* head = set->cached;
        entry.previous_charge = head ? head->previous_charge : &entry;
        entry.next_charge = head ? head : &entry;
        entry.previous_charge->next_charge = entry.next_charge->previous_charge = &entry;
        if (!head)
            set->cached = &entry;
    }
}

void unlink_charge(Entry& entry) {
    if (auto* set = user::workload::resident_set(entry.payer)) {
        --set->cache_count;
        if (set->cached == &entry)
            set->cached = entry.next_charge == &entry ? nullptr : entry.next_charge;
        entry.previous_charge->next_charge = entry.next_charge;
        entry.next_charge->previous_charge = entry.previous_charge;
        entry.previous_charge = entry.next_charge = nullptr;
    }
    entry.payer = nullptr;
}

void remove(Entry& entry, Index::Changes& changes) { // index_lock and key's shard held
    if (entry.payer) {
        auto* payer = entry.payer;
        unlink_charge(entry);
        user::workload::release_memory(payer, page_size, user::workload::cached);
    }
    if (entry.object) {
        const auto shard = shard_for(entry.object, entry.page);
        if (entry.overflow) {
            auto** link = &shards[shard].overflow;
            while (*link != &entry) {
                if (!*link)
                    debug::panic("cache", "missing emergency page");
                link = &(*link)->overflow_next;
            }
            *link = entry.overflow_next;
            entry.overflow_next = nullptr;
            entry.overflow = false;
        } else if (!entry.object->pages[shard].replace(entry, nullptr, changes))
            debug::panic("cache", "missing indexed page");
        if (entry.object->managed) {
            replacement.add(entry);
            if (entry.object->managed_slots)
                --*entry.object->managed_slots;
        }
        if (entry.object->kind == Kind::data)
            --data_resident;
    }
    if (!entry.object && entry.physical)
        --reusable_frames;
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
void retire_entry(Entry& entry, Index::Changes& changes) {
    remove(entry, changes);
    entry.object = nullptr;
    entry.initialized = false;
    if (entry.physical) {
        entry.next_resident = reusable;
        if (reusable)
            reusable->previous_resident = &entry;
        reusable = &entry;
        ++reusable_frames;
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
        object.dirty_low = object.dirty_high = entry.page;
    } else {
        if (entry.page < object.dirty_low)
            object.dirty_low = entry.page;
        if (entry.page > object.dirty_high)
            object.dirty_high = entry.page;
    }
    unsigned run = 1;
    if (object.dirty_tail && object.dirty_tail->page + 1 == entry.page) {
        run = __atomic_load_n(&object.dirty_run, __ATOMIC_RELAXED);
        if (run < write_io_pages)
            ++run;
    }
    __atomic_store_n(&object.dirty_run, run, __ATOMIC_RELAXED);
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
    LockedIrq guard(shards[shard_for(entry.object, entry.page)].lock);
    if (!entry.pins)
        debug::panic("cache", "page pin underflow");
    --entry.pins;
}

// Pins retain descriptor identity while contents locks are released. Drop a
// bounded group under only its affected shards; no backend callback or reference
// destruction may occur inside this index transition.
void unpin_entries(Entry* const* selected, unsigned count) {
    const auto maximum = unsigned(tuning::get(tuning::io_completion_pages));
    for (unsigned i = 0; i < count;) {
        auto* entry = selected[i];
        if (!entry) {
            ++i;
            continue;
        }
        const auto shard = shard_for(entry->object, entry->page);
        const auto stop = count - i > maximum ? i + maximum : count;
        LockedIrq guard(shards[shard].lock);
        do {
            if (!entry->pins)
                debug::panic("cache", "completion pin underflow");
            --entry->pins;
        } while (++i < stop && (entry = selected[i]) &&
                 shard_for(entry->object, entry->page) == shard);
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

Object* next_dirty(DirtySet& set, bool* multiple) {
    LockedIrq guard(index_lock);
    auto* result = set.first;
    if (result)
        set.first = result->local_next;
    if (multiple)
        *multiple = result && result != set.first;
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

static void release_many(Object* object, unsigned count) {
    if (!object || !count)
        return;
    const auto old = __atomic_fetch_sub(&object->references, count, __ATOMIC_ACQ_REL);
    if (old < count)
        debug::panic("cache", "backing reference underflow");
    if (old == count) {
        if (!object->destroy)
            debug::panic("cache", "backing lost initial owner");
        object->destroy(object);
    }
}

void release(Object* object) {
    release_many(object, 1);
}

// Coordinator and all shards held. No allocation, contents wait or destruction.
static long select_entry(Object& object, uint64_t page, Entry*& selected, Object*& retired,
                         uint64_t owner, unsigned& scans, uint64_t& probes, bool continuing,
                         Index::Changes& changes, bool emergency, bool& fund) {
    if (object.exclusive != owner)
        return -TU_EBUSY;
    bool split = false;
    if (auto* entry = find_entry(object, page, &split)) {
        if (entry->pins == UINT32_MAX)
            return -TU_EAGAIN;
        entry->hot |= entry->referenced;
        entry->referenced = true;
        bump(activity.hits);
        selected = entry;
        ++entry->pins;
    } else {
        // Fund before displacing a victim. A removal within this tree can
        // only add a new split if it also returns a branch to changes.
        if (split && !changes.available() && !emergency) {
            fund = true;
            return 0;
        }
        if (!continuing) {
            bump(activity.misses);
            probes = replacement.passes();
        }
        while (scans) {
            if (!probes)
                return -TU_EAGAIN;
            --probes;
            --scans;
            // Namespace churn and unlink can retire entire files. Prefer their
            // already-backed descriptors before growing another working set.
            // A concurrent shrink fences new admissions below selection_limit.
            const bool reuse =
                reusable && !reusable->pins && reusable->slot < selection_limit &&
                (object.kind != Kind::data || (reusable->slot >= metadata_reserve &&
                                               data_resident < page_budget - metadata_reserve));
            // Spare descriptors are not spare RAM. Under pressure ask the
            // domain to retire cold aliases rather than backing another slot.
            // Recycled entries already have storage. Keep one demand window
            // available even for a newly mounted or very small domain.
            if (!reuse && object.managed_slots && *object.managed_slots >= io_pages &&
                __atomic_load_n(&automatic_growth, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&frame_count, __ATOMIC_RELAXED) >=
                    __atomic_load_n(&working_set, __ATOMIC_ACQUIRE))
                return -TU_EAGAIN;
            const auto slot = reuse ? reusable->slot : replacement.next();
            if (slot >= selection_limit)
                continue;
            auto& entry = entries[slot];
            if (object.kind == Kind::data &&
                (slot < metadata_reserve || (!entry.physical && data_resident >= data_budget())))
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
            auto* payer = object.kind == Kind::data ? user::workload::io_owner() : nullptr;
            if (payer && payer == entry.payer)
                unlink_charge(entry); // An equivalent incoming page can reuse the reservation.
            else if (payer &&
                     !user::workload::reserve_memory(payer, page_size, user::workload::cached))
                return -TU_ENOMEM;
            selected = &entry;
            entry.hot = false;
            auto& ghost = ghosts[(object.identity ^ page) % 4096];
            if (ghost.identity == object.identity && ghost.page == page) {
                entry.hot = true;
                ghost = {};
                bump(refaults);
            }
            entry.referenced = true;
            retired = entry.object;
            remove(entry, changes);
            if (payer)
                link_charge(entry, payer);
            if (object.managed) {
                replacement.erase(entry);
                if (object.managed_slots)
                    ++*object.managed_slots;
            }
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
            const auto shard = shard_for(&object, page);
            const auto inserted = object.pages[shard].insert(entry, changes);
            if (inserted == Index::Result::need_branch && emergency) {
                entry.overflow = true;
                entry.overflow_next = shards[shard].overflow;
                shards[shard].overflow = &entry;
            } else if (inserted != Index::Result::inserted)
                debug::panic("cache", "invalid page insertion");
            break;
        }
    }
    return 0;
}

// A range selection pins stable slots and counts missing frames under the
// index. Fund those frames together outside the index, then publish each under
// its contents lock. A competing fill may win a slot. Return unused backing
// on every exit, including cancellation, short allocation and injected faults.
struct FrameBatch {
    // Storage is funded by a single bounded I/O batch. A large mapping
    // can lend a run across batches without enlarging stack scratch.
    static_assert(io_pages >= memory::PageAllocator::batch_capacity &&
                  (io_pages & (io_pages - 1)) == 0);
    memory::Folio* reserved = nullptr;
    uint64_t spare[io_pages];
    unsigned needed = 0, available = 0;

    FrameBatch() = default;
    FrameBatch(const FrameBatch&) = delete;
    FrameBatch& operator=(const FrameBatch&) = delete;

    ~FrameBatch() {
        while (available) {
            const auto n = available < memory::PageAllocator::batch_capacity
                               ? available
                               : memory::PageAllocator::batch_capacity;
            available -= n;
            if (!memory::pages.release_batch(spare + available, n))
                debug::panic("cache", "unclaimed batch lost frames");
        }
    }

    uint64_t take(uint64_t index) {
        if (reserved && *reserved)
            return reserved->take();
        if (!available && needed > 1) {
            // Align both coordinates. Keep independent PFN ownership so a
            // dirty sector, truncate or pin never traps an entire folio.
            auto order = unsigned(tuning::get(tuning::cache_folio_order));
            while (order && ((1u << order) > needed || (index & ((1u << order) - 1))))
                --order;
            if (order) {
                memory::Folio run(order);
                if (run) {
                    available = unsigned(run.size());
                    needed -= available;
                    for (unsigned i = available; i; --i)
                        spare[i - 1] = run.take();
                    memory::record(memory::Counter::cache_runs);
                    memory::record(memory::Counter::cache_run_pages, available);
                    return spare[--available];
                }
            }
            const auto n = needed < memory::PageAllocator::batch_capacity
                               ? needed
                               : memory::PageAllocator::batch_capacity;
            available = memory::pages.allocate_batch(spare, n);
            needed -= n;
        }
        return available ? spare[--available] : memory::pages.allocate();
    }
};

// Consumes the selection pin on failure; success retains a contents lock.
static long lock_storage(Object& object, Entry* selected, bool resident_only,
                         FrameBatch* frames = nullptr) {
    if (!selected->contents.lock()) {
        unpin(*selected);
        return -TU_EINTR;
    }
    long error = failure(object);
    if (!error && frames && frames->reserved && *frames->reserved && selected->physical &&
        !selected->initialized) {
        // A clock victim may carry storage from a previous identity. Exchange
        // it only before initialization, under sole ownership. No borrowed
        // address, pending read or replacement pin can observe this exchange.
        uint64_t retired = 0;
        {
            LockedIrq guard(shards[shard_for(&object, selected->page)].lock);
            if (selected->pins == 1) {
                retired = selected->physical;
                selected->physical = frames->reserved->take();
            }
        }
        if (retired && !memory::pages.release(retired))
            debug::panic("cache", "failed to release recycled folio member");
    }
    if (!error && !selected->data()) {
        if (resident_only)
            error = -TU_EAGAIN;
        else {
            uint64_t frame = 0;
#if TUNIX_SELF_TESTS
            if (!fail_frame())
#endif
                frame = frames ? frames->take(selected->page) : memory::pages.allocate();
            if (!frame || !memory::physical_pointer({frame})) {
                if (frame && !memory::pages.release(frame))
                    debug::panic("cache", "allocation rollback lost frame");
                bump(activity.pressure);
                error = -TU_ENOMEM;
            } else {
                // The pin prevents rekeying. Only this shard can observe the
                // new backing, and global scans already acquire every shard.
                LockedIrq guard(shards[shard_for(&object, selected->page)].lock);
                selected->physical = frame;
                __atomic_add_fetch(&frame_count, 1u, __ATOMIC_RELAXED);
            }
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
                           unsigned count, unsigned& used, uint64_t owner,
                           FrameBatch* frames = nullptr) {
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
    uint64_t probes = 0;
    Index::Changes changes;
    bool continuing = false, emergency = false;
    while (used < count && !error) {
        bool fund = false;
        constexpr unsigned scan_slice = 64;
        const unsigned allowance = remaining < scan_slice ? unsigned(remaining) : scan_slice;
        unsigned scans = allowance;
        {
            IndexGuard guard(index_lock);
            while (used < count) {
                error = select_entry(object, pages ? pages[used] : first + used, selected[used],
                                     retired[used], owner, scans, probes, continuing, changes,
                                     emergency, fund);
                if (error || !selected[used])
                    break;
                if (frames && !selected[used]->data())
                    ++frames->needed;
                ++used;
                continuing = false;
            }
        }
        remaining -= allowance - scans;
        if (fund) {
            // The index may change during allocation. Retry from lookup
            // without charging a miss or consuming the clock budget twice.
#if TUNIX_SELF_TESTS
            if (__atomic_exchange_n(&fail_branch_allocation, false, __ATOMIC_RELAXED))
                emergency = true;
            else
#endif
                emergency = !changes.prepare();
            continue;
        }
        if (!error && used < count) {
            if (!remaining) {
                error = -TU_EAGAIN;
            }
            continuing = true;
        }
    }
    if (error == -TU_EAGAIN)
        bump(activity.pressure);
    for (unsigned i = 0; i < used;) {
        auto* previous = retired[i];
        unsigned start = i++;
        while (i < used && retired[i] == previous)
            ++i;
        release_many(previous, i - start);
    }
    return error;
}

// Caller owns the matching shard. A hit pin preserves the key after
// dropping this shard, including while waiting for another page in a batch.
static Entry* pin_hit(Object& object, uint64_t page, bool demand = true) {
    auto* e = find_entry(object, page);
    if (!e || e->pins == UINT32_MAX)
        return nullptr;
    if (demand) {
        e->hot |= e->referenced;
        e->referenced = true;
    }
    ++e->pins;
    return e;
}

static long prepare(Object& object, uint64_t page, Entry*& output, uint64_t owner,
                    bool resident_only = false) {
    if (output || !object.read || page > UINT64_MAX / page_size)
        return -TU_EINVAL;
    if (const auto error = failure(object))
        return error;
    Entry* selected = nullptr;
    {
        LockedIrq guard(shards[shard_for(&object, page)].lock);
        if (__atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE) != owner)
            return -TU_EBUSY;
        selected = pin_hit(object, page);
        if (selected) {
            bump(activity.hits);
            bump(shard_hits);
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

ResidentBatch::~ResidentBatch() {
    reset();
}

void ResidentBatch::reset() {
    if (!count_)
        return;
    for (unsigned i = count_; i; --i)
        entries_[i - 1]->contents.unlock();
    unpin_entries(entries_, count_);
    count_ = 0;
}

long ResidentBatch::acquire(Object& object, uint64_t first, unsigned count) {
    storage_profile::Scope profile(storage_profile::Phase::cache_acquire,
                                   uint64_t(count) * page_size);
    if (count_ || !object.managed || !count || count > io_pages ||
        first > UINT64_MAX / page_size - (count - 1))
        return -TU_EINVAL;
    if (auto error = failure(object))
        return error;
    const auto quantum = unsigned(tuning::get(tuning::page_batch_pages));
    unsigned pinned = 0;
    long error = 0;
    while (pinned < count && !error) {
        const auto stop = pinned + quantum < count ? pinned + quantum : count;
        const auto shard = shard_for(&object, first + pinned);
        LockedIrq guard(shards[shard].lock);
        if (__atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE))
            error = -TU_EBUSY;
        while (!error && pinned < stop && shard_for(&object, first + pinned) == shard) {
            auto* entry = pin_hit(object, first + pinned);
            if (!entry)
                error = -TU_EAGAIN;
            else
                entries_[pinned++] = entry;
        }
    }
    if (pinned) {
        __atomic_add_fetch(&activity.hits, pinned, __ATOMIC_RELAXED);
        __atomic_add_fetch(&shard_hits, pinned, __ATOMIC_RELAXED);
    }
    // The same increasing order is used for writeback and replacement.
    // Never wait for contents under IRQ exclusion or with a shard held.
    while (!error && count_ < pinned) {
        auto* entry = entries_[count_];
        if (!entry->contents.lock()) {
            error = -TU_EINTR;
            break;
        }
        ++count_;
        if (!entry->data() || !entry->initialized)
            error = -TU_EAGAIN;
    }
    if (!error)
        error = failure(object);
    if (error) {
        unpin_entries(entries_ + count_, pinned - count_);
        reset();
    }
    return error;
}

long ResidentBatch::read(unsigned within, void* destination, size_t bytes) const {
    if (!destination || !count_ || within >= page_size || bytes > count_ * page_size - within)
        return -TU_EINVAL;
    auto* dst = static_cast<uint8_t*>(destination);
    for (unsigned i = 0; bytes; ++i) {
        const auto amount = bytes < page_size - within ? bytes : page_size - within;
        x86::copy_ram(dst, entries_[i]->data() + within, amount);
        dst += amount;
        bytes -= amount;
        within = 0;
    }
    return 0;
}

long ResidentBatch::transfer(vfs::Transfer& target, size_t position, unsigned within, size_t bytes,
                             void* context, long (*admit)(void*)) {
    if (!target.resident || !count_ || within >= page_size || !bytes ||
        bytes > count_ * page_size - within || within + bytes <= (count_ - 1) * page_size)
        return -TU_EAGAIN;
    uint8_t* pages[io_pages];
    for (unsigned i = 0; i < count_; ++i)
        pages[i] = entries_[i]->data();

    struct Admission {
        ResidentBatch& batch;
        void* context;
        long (*admit)(void*);

        static long prepare(void* pointer) {
            auto& a = *static_cast<Admission*>(pointer);
            if (auto error = a.admit(a.context))
                return error;
            return a.batch.dirty_all();
        }
    } admission{*this, context, admit};

    const vfs::ResidentIo io{pages, within, bytes, &admission,
                             admit ? Admission::prepare : nullptr};
    return target.resident(target.context, position, io);
}

long ResidentBatch::dirty_all() {
    auto& object = *entries_[0]->object;
    if (auto error = failure(object))
        return error;
    if (!object.accepts_writes() || __atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE))
        return -TU_EROFS;
    for (unsigned i = 0; i < count_; ++i)
        if (entries_[i]->version == UINT64_MAX) {
            fail(object, -TU_EOVERFLOW);
            return -TU_EOVERFLOW;
        }
    {
        LockedIrq guard(index_lock);
        for (unsigned i = 0; i < count_; ++i) {
            auto& entry = *entries_[i];
            ++entry.version;
            if (!dirty(entry))
                mark_dirty(entry);
        }
    }
    return 0;
}

long ResidentBatch::writable_frames(FramePin* output, unsigned count) {
    if (!output || !count || count != count_)
        return -TU_EINVAL;
    for (unsigned i = 0; i < count; ++i)
        if (output[i] || !entries_[i]->physical || entries_[i]->object->kind != Kind::data)
            return -TU_EINVAL;
    if (auto e = dirty_all())
        return e;
    // Transfer the exact index references held by acquire(). Do not
    // release a contents lease until all dirty versions are published.
    while (count_) {
        const auto i = --count_;
        output[i].entry_ = entries_[i];
        entries_[i]->contents.unlock();
    }
    return 0;
}

long ResidentBatch::store(unsigned within, const void* source, size_t bytes) {
    if (!source || !count_ || within >= page_size || bytes > count_ * page_size - within ||
        bytes + within <= (count_ - 1) * page_size)
        return -TU_EINVAL;
    if (auto e = dirty_all())
        return e;
    auto* src = static_cast<const uint8_t*>(source);
    for (unsigned i = 0; bytes; ++i) {
        const auto amount = bytes < page_size - within ? bytes : page_size - within;
        x86::copy_ram(entries_[i]->data() + within, src, amount);
        src += amount;
        bytes -= amount;
        within = 0;
    }
    return 0;
}

void FramePin::try_range(Object& object, uint64_t first, unsigned count, uint64_t demand,
                         FramePin* output) {
    if (!count || !output || !object.managed || object.kind != Kind::data || failure(object) ||
        first > UINT64_MAX / page_size - (count - 1))
        return;
    const auto quantum = unsigned(tuning::get(tuning::page_batch_pages));
    for (unsigned i = 0; i < count;) {
        const auto shard = shard_for(&object, first + i);
        const auto start = i;
        const auto batch = count - i > quantum ? quantum : count - i;
        {
            LockedIrq guard(shards[shard].lock);
            if (__atomic_load_n(&object.exclusive, __ATOMIC_ACQUIRE))
                return;
            do {
                if (output[i])
                    debug::panic("cache", "speculative pin already owned");
                if (first + i != demand)
                    output[i].entry_ = pin_hit(object, first + i, false);
            } while (++i < start + batch && shard_for(&object, first + i) == shard);
        }
        // Each candidate now retains a stable key. Contents readiness
        // belongs to the page lock, never to the index lookup above.
        for (auto j = start; j < i; ++j) {
            auto* entry = static_cast<Entry*>(output[j].entry_);
            if (!entry)
                continue;
            if (entry->contents.try_lock()) {
                const auto ready = entry->initialized && entry->physical && !failure(object);
                entry->contents.unlock();
                if (ready)
                    continue;
            }
            output[j].reset();
        }
    }
}

bool resident(Object& object, uint64_t page) {
    FramePin pin;
    FramePin::try_range(object, page, 1, UINT64_MAX, &pin);
    return bool(pin);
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
        error = object.read(object.context, page, selected->data());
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
    FrameBatch frames;
    long error = failure(object);
    if (!error)
        error = select_entries(object, first, nullptr, batch, count, selected, owner, &frames);
    for (unsigned i = 0; i < selected; ++i) {
        if (error) {
            unpin(*batch[i]);
            continue;
        }
        error = lock_storage(object, batch[i], false, &frames);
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
            buffers[n] = batch[i + n]->data();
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
    prefilled_ = nullptr;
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

long ReadBatch::prepare(Object& object, uint64_t first, unsigned count, memory::Folio* run) {
    if (count_ || !object.managed)
        return -TU_EINVAL;
    unsigned selected = 0;
    FrameBatch frames;
    frames.reserved = run;
    auto error = select_entries(object, first, nullptr, entries_, count, selected, 0, &frames);
    count_ = selected;
    for (unsigned i = 0; i < selected && !error; ++i) {
        error = lock_storage(object, entries_[i], false, &frames);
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
    return index < count_ && entries_[index] ? entries_[index]->data() : nullptr;
}

user::workload::Controller* ReadBatch::payer() const {
    return count_ ? entries_[0]->payer : nullptr;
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
                retire_entry(*entry, guard.retired);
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

// The dirty envelope can include clean gaps and old edges. Only walk keys
// when the work is bounded by the number of actual dirty pages.
static bool dense_dirty(const Object& object) {
    return object.dirty_pages && object.dirty_high - object.dirty_low < 2ull * object.dirty_pages;
}

bool WritebackBatch::dense_window(Object& object, uint64_t& first) {
    LockedIrq guard(index_lock);
    if (object.dirty_pages < maximum || !dense_dirty(object))
        return false;
    first = object.dirty_low;
    return true;
}

long WritebackBatch::claim(Object& object, unsigned maximum_pages, uint64_t* cursor,
                           bool contiguous) {
    if (count_ || !maximum_pages || maximum_pages > maximum || !object.managed)
        return -TU_EINVAL;
    if (const auto error = failure(object))
        return error;
    {
        IndexGuard guard(index_lock);
        auto take = [&](Entry* entry) {
            if (entry->write_pending || entry->pins == UINT32_MAX)
                return;
            entry->write_pending = true;
            ++entry->pins;
            entries_[count_++] = entry;
        };
        if (cursor) {
            for (unsigned i = 0; i < maximum_pages && *cursor <= object.dirty_high; ++i) {
                const auto page = (*cursor)++;
                if (auto* e = find_entry(object, page); e && dirty(*e))
                    take(e);
            }
        } else if (contiguous && object.dirty_head) {
            const auto start = object.dirty_head->page;
            for (unsigned i = 0; i < maximum_pages; ++i) {
                auto* entry = find_entry(object, start + i);
                if (!entry || !dirty(*entry) || entry->write_pending || entry->pins == UINT32_MAX)
                    break;
                take(entry);
            }
        } else {
            for (auto* entry = object.dirty_head; entry && count_ < maximum_pages;
                 entry = entry->dirty_next)
                take(entry);
        }
    }
    order_pages();
    return count_ ? 0 : -TU_EAGAIN;
}

user::workload::Controller* WritebackBatch::payer(unsigned index) const {
    return index < count_ ? entries_[index]->payer : nullptr;
}

Object& WritebackBatch::owner(unsigned index) const {
    return *entries_[index]->object;
}

bool WritebackBatch::claim_group(DirtySet& set) {
    if (count_)
        return false;
    {
        IndexGuard guard(index_lock);
        auto* first = set.first;
        if (!first || first->local_next == first)
            return false;
        // Keep the single-owner pipeline for long streams and partially
        // submitted files. First prove a complete prefix fits the quantum.
        // The index guard keeps the lists stable until we pin that prefix.
        auto* obj = first;
        unsigned selected = 0;
        do {
            if (!obj->managed || !obj->dirty_pages || failure(*obj) ||
                obj->dirty_pages > maximum - selected)
                break;
            for (auto* e = obj->dirty_head; e; e = e->dirty_next)
                if (e->write_pending || e->pins == UINT32_MAX)
                    return false;
            selected += obj->dirty_pages;
            obj = obj->local_next;
        } while (obj != first && selected < maximum);
        if (selected <= first->dirty_pages)
            return false;
        while (count_ < selected) {
            for (auto* e = set.first->dirty_head; e; e = e->dirty_next) {
                e->write_pending = true;
                ++e->pins;
                entries_[count_++] = e;
            }
            set.first = set.first->local_next;
        }
    }
    order_pages();
    return true;
}

void WritebackBatch::order_pages() {
    // Never nest content locks across objects. The completion path can
    // acquire one file's worth in logical order without an AB/BA cycle.
    for (unsigned i = 1; i < count_; ++i) {
        auto* entry = entries_[i];
        unsigned j = i;
        while (j && entries_[j - 1]->object == entry->object &&
               entries_[j - 1]->page > entry->page) {
            entries_[j] = entries_[j - 1];
            --j;
        }
        entries_[j] = entry;
    }
}

long WritebackBatch::capture(void* snapshot) {
    if (!count_ || !snapshot || captured_)
        return -TU_EINVAL;
    for (unsigned i = 0; i < count_; ++i) {
        auto& entry = *entries_[i];
        if (!entry.contents.lock())
            return -TU_EINTR;
        versions_[i] = entry.version;
        x86::copy_ram(static_cast<uint8_t*>(snapshot) + i * page_size, entry.data(), page_size);
        entry.contents.unlock();
    }
    captured_ = true;
    for (unsigned i = 0; i < count_; ++i)
        bump(activity.writes);
    bump(activity.write_requests);
    bump(activity.writeback_batches);
    return 0;
}

unsigned WritebackBatch::finish(long error) {
    if (!error && !captured_)
        error = -TU_EAGAIN; // A claimed but unpublished image cannot clean any version.
    captured_ = false;
    unsigned completed = 0;
    const auto maximum = unsigned(tuning::get(tuning::io_completion_pages));
    for (unsigned first = 0; first < count_;) {
        auto* object = entries_[first]->object;
        if (error && error != -TU_EAGAIN)
            fail(*object, error);
        unsigned n = 1;
        while (n < maximum && first + n < count_ && entries_[first + n]->object == object)
            ++n;
        unsigned mask = 0;
        // prepare sorted the pinned entries. Ordered contents locks protect the
        // captured versions while one bounded index transition cleans the group.
        for (unsigned i = first; i < first + n; ++i) {
            auto& entry = *entries_[i];
            if (!entry.contents.lock())
                debug::panic("cache", "cannot retire writeback snapshot");
            mask |= 1u << (shard_for(entry.object, entry.page));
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
    count_ = 0;
    return completed;
}

long prepare_replacements(Object& object, const uint64_t* pages, ReplacementPin* const* pins,
                          unsigned count, const uint8_t* append) {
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
    FrameBatch frames;
    long error = select_entries(object, 0, pages, selected, count, used, 0, &frames);
    // Frame allocation and contents synchronization stay outside index admission.
    // On error every output stays empty; new clean entries remain indexed until
    // the owner cancels its prepared residency or a later operation reuses them.
    for (unsigned i = 0; i < used; ++i) {
        if (error) {
            unpin(*selected[i]);
            continue;
        }
        error = lock_storage(object, selected[i], false, &frames);
        if (!error) {
            pins[i]->entry_ = selected[i];
            if (append && !selected[i]->initialized) {
                pins[i]->prefilled_ = append + i * page_size;
                x86::copy_ram(selected[i]->data(), pins[i]->prefilled_, page_size);
            }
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
        if (!entry || entry->object != &object || !entry->data() || !input[i])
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
        if (!error &&
            (!object.accepts_writes() || __atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE)))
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
            if (entry->initialized || pins[i]->prefilled_ != input[i])
                x86::copy_ram(entry->data(), input[i], page_size);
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
            mask |= 1u << (shard_for(entry->object, entry->page));
    IndexGuard guard(index_lock, mask);
    for (unsigned i = 0; i < count; ++i)
        if (auto* entry = static_cast<Entry*>(pins[i]->entry_)) {
            if (!entry->pins)
                debug::panic("cache", "replacement pin underflow");
            --entry->pins;
            pins[i]->entry_ = nullptr;
            pins[i]->prefilled_ = nullptr;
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
    return entry_ ? static_cast<Entry*>(entry_)->data() : nullptr;
}

uint8_t* Lease::writable() {
    if (!entry_)
        return nullptr;
    auto& entry = *static_cast<Entry*>(entry_);
    if (!entry.object->accepts_writes() || failure(*entry.object) ||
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
    return entry.data();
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
    return entry_ ? static_cast<Entry*>(entry_)->physical : 0;
}

user::owned::Page& FramePin::owner() const {
    return *static_cast<Entry*>(entry_);
}

user::workload::Controller* FramePin::loan_owner(user::owned::Page& page) {
    return static_cast<Entry&>(page).payer;
}

void FramePin::return_loan(user::owned::Page& page) {
    unpin(static_cast<Entry&>(page));
}

bool Lease::pin_frame(FramePin& pin) {
    if (!entry_ || pin.entry_)
        return false;
    auto& entry = *static_cast<Entry*>(entry_);
    if (entry.object->kind != Kind::data || !entry.physical || !entry.initialized)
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
        mask |= 1u << (shard_for(&object, first + i));
    IndexGuard guard(index_lock, mask);
    for (unsigned i = 0; i < count; ++i)
        if (auto* entry = find_entry(object, first + i); entry && dirty(*entry))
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
                mask |= 1u << (shard_for(&object, first + i));
        }
        IndexGuard guard(index_lock, mask);
        if (object.exclusive != owner || object.frozen || object.reserved_dirty)
            return -TU_EBUSY;
        // After a managed owner has permanently retired the range even
        // a failed writeback must be able to return its frames.
        if (const auto error = failure(object); error && !(abandon_dirty && object.queue_writeback))
            return error;
        auto retire = [&](Entry& entry) {
            if (dirty(entry))
                clean(entry);
            retire_entry(entry, guard.retired);
            ++retired;
        };
        if (count <= 64) {
            // Alias retirement usually names one or two pages. Use the identity
            // index instead of rescanning the entire descriptor pool per fault.
            Entry* selected[64]{};
            for (unsigned i = 0; i < count; ++i)
                if (auto* e = find_entry(object, first + i)) {
                    if (e->pins || (!abandon_dirty && dirty(*e)))
                        return -TU_EBUSY;
                    selected[i] = e;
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
    release_many(&object, retired);
    return 0;
}

static long flush_impl(Object& object, uint64_t owner, bool background, bool held = false,
                       uint64_t first = 0, uint64_t pages = UINT64_MAX / page_size + 1,
                       bool persist = true, unsigned maximum = UINT32_MAX,
                       unsigned* completed = nullptr) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::cache_flush, 0);
    if (object.queue_writeback)
        return -TU_EAGAIN; // The owner supplies its own sync and completion fence.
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
    bool indexed_range = pages <= capacity;
    {
        IndexGuard guard(index_lock);
        cursor = object.dirty_head;
        last = object.dirty_tail;
        // Dense random dirtying can span many snapshots in FIFO order. Walk
        // logical page keys instead, preserving device merges across batches.
        // Bound the work by the dirty population, including stale envelope
        // edges after partial cleaning. Sparse and background walkers keep
        // the age list so neither holes nor redirtying can starve older data.
        if (!background && object.write_vector && object.dirty_pages > capacity &&
            object.dirty_pages <= maximum && object.dirty_low >= first &&
            object.dirty_high - first < pages && dense_dirty(object)) {
            first = object.dirty_low;
            pages = object.dirty_high - first + 1;
            indexed_range = true;
        }
    }
    // Publication/writeback exclude retirement and other cleaners. Newly dirtied
    // pages append after last; they belong to a later completion, not this fence.
    const auto batch_limit = background ? unsigned(tuning::get(tuning::writeback_pages)) : capacity;
    uint64_t range_cursor = 0;
    if (indexed_range)
        cursor = nullptr;
    while ((cursor || (indexed_range && range_cursor < pages)) && attempted < maximum) {
        unsigned count = 0;
        {
            IndexGuard guard(index_lock);
            // Bound probes, not just hits, under the IRQ-disabled index lock.
            const auto stop = range_cursor + capacity;
            while (indexed_range && range_cursor < pages && range_cursor < stop &&
                   count < batch_limit && count < maximum - attempted) {
                const auto page = first + range_cursor++;
                auto* entry = find_entry(object, page);
                if (!entry || !dirty(*entry))
                    continue;
                if (entry->pins == UINT32_MAX) {
                    error = -TU_EAGAIN;
                    break;
                }
                ++entry->pins;
                written[count++] = entry;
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
            if (object.write_vector)
                n = count - i < limit ? count - i : limit;
            else if (object.write_pages)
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
                buffers[locked] = entry.data();
            }
            if (!error)
                error = failure(object);
            if (!error) {
                for (unsigned j = 0; j < n; ++j)
                    bump(activity.writes); // Page attempts, not hardware command count.
                bump(activity.write_requests);
                user::workload::IoScope scope(written[i]->payer);
                if (object.write_vector)
                    error = object.write_vector(object.context, {written + i, n});
                else if (object.write_pages)
                    error = object.write_pages(object.context, written[i]->page, buffers, n);
                else
                    error = object.write
                                ? object.write(object.context, written[i]->page, buffers[0])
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

static void refresh_working_set(uint64_t free, unsigned reserve) {
    const auto frames = __atomic_load_n(&frame_count, __ATOMIC_RELAXED);
    const auto pages = dirtyable_pages(free, frames, reserve, capacity, maximum_capacity);
    __atomic_store_n(&working_set, pages, __ATOMIC_RELEASE);
}

unsigned data_budget() {
    const auto slots = budget();
    if (!__atomic_load_n(&automatic_growth, __ATOMIC_ACQUIRE))
        return slots - metadata_reserve;
    const auto pages = __atomic_load_n(&working_set, __ATOMIC_ACQUIRE);
    return (pages < slots ? pages : slots) - metadata_reserve;
}

bool can_back_data(unsigned pages) {
    if (!__atomic_load_n(&automatic_growth, __ATOMIC_ACQUIRE))
        return true;
    const auto frames = __atomic_load_n(&frame_count, __ATOMIC_RELAXED);
    const auto budget = __atomic_load_n(&working_set, __ATOMIC_ACQUIRE);
    const auto spare = frames >= budget ? 0 : budget - frames;
    if (pages <= spare)
        return true;
    LockedIrq lock(index_lock);
    return pages - spare <= reusable_frames;
}

static unsigned dirty_budget() {
    const auto ceiling = unsigned(tuning::get(tuning::cache_max_pages));
    const auto budget = __atomic_load_n(&working_set, __ATOMIC_ACQUIRE);
    return ceiling && ceiling < budget ? ceiling : budget;
}

// Do not allow all provisioned slots to become dirty, even during a burst
// between two samples or while the pool is still growing.
static uint64_t global_dirty_limit() {
    const auto budget = dirty_budget();
    return uint64_t(page_budget < budget ? page_budget : budget) * 3 / 4;
}

static DirtyLimits device_limits() {
    return dirty_limits(dirty_budget(), unsigned(tuning::get(tuning::dirty_percent)),
                        unsigned(tuning::get(tuning::dirty_background_percent)),
                        unsigned(tuning::get(tuning::dirty_device_pages)));
}

uint64_t dirty_delay(Object& object, unsigned reserve) {
    LockedIrq guard(index_lock);
    auto& d = device(object);
    const auto local =
        d.dirty_pages + d.descendant_dirty + d.reserved_dirty + d.descendant_reserved + reserve;
    return dirty_pause(local, device_limits(), tuning::get(tuning::dirty_pause_us) * 1000);
}

long begin_shared_publication(Object& object, unsigned pages, unsigned& token, uint64_t owner) {
    if (!object.publication.lock_shared(token))
        return -TU_EINTR;
    long error = 0;
    {
        LockedIrq guard(index_lock);
        const auto limit = device_limits().hard;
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
                 dirty_pages + reserved_dirty + pages > global_dirty_limit())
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
        uint64_t global = 0, local = 0;
        unsigned limit;
        long error = 0;
        {
            LockedIrq guard(index_lock);
            limit = device_limits().hard;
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
                global + pages <= global_dirty_limit()) {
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
                retire_entry(entry, guard.retired);
                ++retired;
            }
        }
    }
    // Drop cached references and roll back admission outside the index lock.
    release_many(&object, retired);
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
            retire_entry(entry, guard.retired);
            ++retired;
        }
    }
    release_many(&object, retired);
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
void fail_next_branch_allocation() {
    __atomic_store_n(&fail_branch_allocation, true, __ATOMIC_RELAXED);
}

void fail_next_descriptor_allocation() {
    __atomic_store_n(&fail_descriptor_allocation, true, __ATOMIC_RELAXED);
}

void fail_next_frame_allocation(unsigned successes) {
    __atomic_store_n(&fail_frame_countdown, successes + 1, __ATOMIC_RELAXED);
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
            if (entry.object || entry.pins || entry.physical) {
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
    }
    for (;;) {
        IndexGuard guard(index_lock);
        for (unsigned i = 0; i < 64 && replacement.initialized > pages; ++i)
            replacement.erase(entries[--replacement.initialized]);
        if (replacement.initialized <= pages)
            break;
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
    if (uint64_t(frames) + current / 4 < current &&
        frames < __atomic_load_n(&working_set, __ATOMIC_ACQUIRE))
        return;
    const auto cap = unsigned(tuning::get(tuning::cache_max_pages));
    const auto free = memory::pages.free_pages();
    const auto reserve = unsigned(tuning::get(tuning::cache_free_pages));
    // The descriptors can outlive a memory-pressure episode. Retire cold
    // pages through their owners even when a shrink cannot detach the tail.
    refresh_working_set(free, reserve);
    const auto target =
        pressure_budget(free, frames, current, cap ? cap : maximum_capacity, reserve);
    if (target > current)
        (void)resize(target, current);
}

bool cold(Object& object, uint64_t page) {
    LockedIrq guard(shards[shard_for(&object, page)].lock);
    auto* entry = find_entry(object, page);
    if (!entry)
        return true;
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
    user::workload::Controller* payer = nullptr;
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
        plan =
            explicit_range
                ? Readahead::Range{start, unsigned(end - start < maximum ? end - start : maximum)}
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
            job = {&object,    plan.first,
                   owner,      object.read_generation,
                   plan.pages, user::workload::io_owner()};
            user::workload::retain_controller(job.payer);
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
                user::workload::release_controller(job.payer);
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
                job = {&object, first,
                       owner,   object.read_generation,
                       count,   user::workload::io_owner()};
                user::workload::retain_controller(job.payer);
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
                user::workload::release_controller(job.payer);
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
    uint64_t token = 0;
    auto& object = *job.object;
    const bool logical = object.enter_read_ahead;
    const bool admitted = !logical || !object.enter_read_ahead(object.context, job.generation,
                                                               job.first, job.count, token);
    if (admitted) {
        if (object.writeback.try_lock()) {
            user::workload::IoScope scope(job.payer);
            if (job.generation == __atomic_load_n(&object.read_generation, __ATOMIC_ACQUIRE) &&
                (logical || job.owner || __atomic_load_n(&object.frozen, __ATOMIC_ACQUIRE)))
                if (!fill_range(object, job.first, job.count, job.owner))
                    bump(activity.readahead_completed);
            object.writeback.unlock();
        }
        if (logical && object.leave_read_ahead)
            object.leave_read_ahead(object.context, token);
    }
    user::workload::release_controller(job.payer);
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

size_t reclaim(size_t maximum, bool age, user::workload::Controller* target) {
    auto* set = user::workload::resident_set(target);
    if (target && !set)
        return 0;
    size_t count = 0, work = 0;
    static unsigned scan_cursor;
    const auto slots = __atomic_load_n(&entries.allocated, __ATOMIC_ACQUIRE);
    // Rotate between bounded owner batches so unreclaimable early entries do
    // not indefinitely prevent later owners from receiving a retirement attempt.
    if (!slots)
        return 0;
    unsigned visited = maximum >= slots / 4 ? slots : unsigned(maximum * 4);
    if (set) {
        // A small owner gets one aging pass, independent of global cache size.
        IndexGuard guard(index_lock);
        if (visited > set->cache_count)
            visited = unsigned(set->cache_count);
    }
    const auto start =
        target ? 0 : __atomic_fetch_add(&scan_cursor, visited, __ATOMIC_RELAXED) % slots;
    auto candidate = [&](unsigned slot) -> Entry* {
        if (set) {
            auto* entry = set->cached;
            if (entry)
                set->cached = entry->next_charge;
            return entry;
        }
        if (slot >= entries.allocated)
            return nullptr;
        auto& entry = entries[slot];
        if (age && user::workload::below_low(entry.payer))
            return nullptr;
        return &entry;
    };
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
            auto* chosen = candidate(slot);
            if (!chosen) {
                if (set)
                    break;
                continue;
            }
            auto& entry = *chosen;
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
            auto* chosen = candidate(slot);
            if (!chosen) {
                if (set)
                    break;
                continue;
            }
            auto& entry = *chosen;
            if ((!entry.object && !entry.physical) || entry.pins || dirty(entry) ||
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
            frame = entry.physical;
            if (retired) {
                ghosts[(retired->identity ^ entry.page) % 4096] = {retired->identity, entry.page};
                bump(evictions);
            }
            remove(entry, guard.retired);
            entry.object = nullptr;
            entry.initialized = false;
            entry.physical = 0;
            if (frame)
                __atomic_sub_fetch(&frame_count, 1u, __ATOMIC_RELAXED);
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
            result.frames += !!entry.physical;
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
                                                device_limits().background;
            for (auto* object = d->members_head; object; object = object->member_next) {
                if (failure(*object) || __atomic_load_n(&object->frozen, __ATOMIC_ACQUIRE))
                    continue;
                // An async owner drains a contiguous prefix starting at
                // dirty_head. An outstanding snapshot cannot make new
                // progress until its provider replies. Try the next file.
                if (object->queue_writeback && object->dirty_head->write_pending)
                    continue;
                // A concurrent writer can publish after our clock sample.
                const auto since = object->dirty_head->dirty_since;
                if (!urgent && (now < since || now - since < age))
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
    if (selected->queue_writeback)
        selected->queue_writeback(selected->context);
    else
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
    refresh_working_set(memory::pages.free_pages(),
                        unsigned(tuning::get(tuning::cache_free_pages)));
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
                refresh_working_set(free, reserve);
                const bool pressure = free < reserve;
                collect_asynchronous_io();
                (void)writeback_step(pressure);
                if (pressure)
                    CommitWork::expedite();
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
