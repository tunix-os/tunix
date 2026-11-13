#include <kernel/owned_pages.hpp>
#include <kernel/compression.hpp>
#include <kernel/object_index.hpp>
#include <kernel/file_cache.hpp>
#include <kernel/heap.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/virtual_memory.hpp>
#include <kernel/debug.hpp>
#include <kernel/thread.hpp>
#include <kernel/clock.hpp>
#include <new>

namespace kernel::user::owned {
namespace {
struct Mapping {
    Space* space = nullptr;
    uintptr_t address = 0;
    Mapping* next = nullptr;
    Mapping* retired_next = nullptr;
};
}

/** Physical lookup is only an index. The descriptor and its logical references
 * survive removal of the resident PFN; protected nonpresent PTEs retain it. */
struct Page {
    uint64_t physical = 0;   ///< Current PFN, stable only under a Pin or isolated operation.
    unsigned references = 1; ///< Atomic logical PTE/object/Ref/Pin ownership, not RSS.
    ObjectNode index;
    SpinLock lock; ///< Never acquire VM topology or allocate while held.
    unsigned pins = 0;
    bool shadow = false;
    cache::FramePin cache_pin{};
    uint64_t identity = 0;
    uint64_t young_ns = 0, retry_ns = 0, compressed_ns = 0;
    unsigned refaults = 0; ///< Cold generations and rejected-page backoff.
    Kind kind = Kind::unclassified;
    State phase = State::resident;
    Mapping first{}; ///< Single-alias pages need no separate membership allocation.
    Mapping* aliases = nullptr;
    Mapping* retired = nullptr; ///< Cursor-visible nodes freed after isolation traversal.
    unsigned mapping_count = 0; ///< Logical aliases, including nonpresent tokens/reservations.
    vm::compressed::Handle* encoded = nullptr; ///< Sole backing while compressed/restoring.
};

namespace {
struct alignas(64) Bucket {
    SpinLock lock;
    ObjectIndex frames;
};

Bucket buckets[64];
thread::WaitQueue changed[64];
uint64_t identities = 0;
#if TUNIX_SELF_TESTS
size_t alias_budget = SIZE_MAX;
#endif

Bucket& bucket(uint64_t physical) {
    return buckets[(physical >> 12) % 64];
}

bool try_retain(Page& page) {
    auto previous = __atomic_load_n(&page.references, __ATOMIC_ACQUIRE);
    while (previous) {
        if (previous == UINT32_MAX)
            debug::panic("owned-pages", "reference overflow");
        if (__atomic_compare_exchange_n(&page.references, &previous, previous + 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return true;
    }
    return false;
}

// Borrow only when a protected PTE/object/pin already owns a logical reference.
Page& borrow(uint64_t physical) {
    auto& b = bucket(physical);
    LockedIrq lock(b.lock);
    auto* node = b.frames.find(physical);
    if (!node)
        debug::panic("owned-pages", "missing physical owner");
    return *static_cast<Page*>(node->object);
}

void insert_physical(Page& page, uint64_t physical) {
    auto& b = bucket(physical);
    LockedIrq lock(b.lock);
    if (!b.frames.insert(page.index, physical, &page))
        debug::panic("owned-pages", "physical owner collision");
}

void remove_physical(Page& page, uint64_t physical) {
    auto& b = bucket(physical);
    LockedIrq lock(b.lock);
    if (!b.frames.remove(page.index))
        debug::panic("owned-pages", "lost physical index");
}

Mapping* allocate_mapping() {
#if TUNIX_SELF_TESTS
    if (!alias_budget)
        return nullptr;
    if (alias_budget != SIZE_MAX)
        --alias_budget;
#endif
    auto* storage = memory::allocate(sizeof(Mapping));
    return storage ? new (storage) Mapping : nullptr;
}

// Admission stays closed until all cursor-visible retired nodes are gone. Free
// bounded batches outside the page lock, then publish the final phase atomically
// with observing an empty retired list. An unmapper never waits for this worker.
void finish(Page& page, State phase) {
    for (;;) {
        Mapping* retired[32];
        unsigned count = 0;
        bool done;
        {
            LockedIrq lock(page.lock);
            while (page.retired && count < 32) {
                auto* node = page.retired;
                page.retired = node->retired_next;
                if (node == &page.first)
                    page.first = {};
                else
                    retired[count++] = node;
            }
            done = !page.retired;
            if (done)
                __atomic_store_n(&page.phase, phase, __ATOMIC_RELEASE);
        }
        for (unsigned i = 0; i < count; ++i)
            memory::deallocate(retired[i]);
        if (done) {
            changed[page.identity % 64].wake_all();
            return;
        }
    }
}
}

bool create(uint64_t physical) {
    if (!physical || (physical & 4095))
        return false;
    auto* storage = memory::allocate(sizeof(Page));
    if (!storage)
        return false;
    auto& page = *new (storage) Page;
    page.physical = physical;
    page.young_ns = clock::now();
    page.identity = __atomic_add_fetch(&identities, uint64_t(1), __ATOMIC_RELAXED);
    if (!page.identity)
        debug::panic("owned-pages", "logical identity exhausted");
    insert_physical(page, physical);
    return true;
}

Ref reference(uint64_t physical) {
    auto& b = bucket(physical);
    LockedIrq lock(b.lock);
    auto* node = b.frames.find(physical);
    if (node) {
        auto* page = static_cast<Page*>(node->object);
        if (try_retain(*page))
            return Ref(page);
    }
    return {};
}

void retain(Page& page) {
    if (!try_retain(page))
        debug::panic("owned-pages", "resurrection of retired page");
}

void retain(uint64_t physical) {
    retain(borrow(physical));
}

void release(Page& page) {
    const auto previous = __atomic_fetch_sub(&page.references, 1u, __ATOMIC_ACQ_REL);
    if (!previous)
        debug::panic("owned-pages", "reference underflow");
    if (previous != 1)
        return;
    // Zero references forbid new index leases. Existing index readers finish
    // before removal; no index/page lock covers final VM or cache reclamation.
    if (page.mapping_count || page.pins || page.retired || page.phase == State::isolating ||
        page.phase == State::restoring)
        debug::panic("owned-pages", "live page at final release");
    const auto physical = page.physical;
    if (physical)
        remove_physical(page, physical);
    if (page.shadow && !memory::protect_shadow_backing({physical}, false))
        debug::panic("owned-pages", "shadow alias retirement failed");
    if (physical && !page.cache_pin && !memory::pages.release(physical))
        debug::panic("owned-pages", "physical retirement failed");
    vm::compressed::release(page.encoded);
    page.~Page();
    memory::deallocate(&page);
}

void release(uint64_t physical) {
    release(borrow(physical));
}

uint64_t adopt_cache(cache::FramePin&& pin) {
    const auto physical = pin.physical();
    if (!physical)
        return 0;
    Page* prepared = nullptr;
    auto& b = bucket(physical);
    for (;;) {
        bool ready = false, inserted = false, missing = false;
        {
            LockedIrq lock(b.lock);
            if (auto* node = b.frames.find(physical)) {
                auto& page = *static_cast<Page*>(node->object);
                if (try_retain(page)) {
                    if (!page.cache_pin)
                        debug::panic("owned-pages", "cache owner collision");
                    ready = true;
                }
            } else if (prepared) {
                prepared->cache_pin = static_cast<cache::FramePin&&>(pin);
                if (!b.frames.insert(prepared->index, physical, prepared))
                    debug::panic("owned-pages", "cache publication collision");
                ready = inserted = true;
            } else
                missing = true;
        }
        if (ready) {
            if (prepared && !inserted) {
                prepared->~Page();
                memory::deallocate(prepared);
            }
            return physical;
        }
        if (missing) {
            auto* storage = memory::allocate(sizeof(Page));
            if (!storage)
                return 0;
            prepared = new (storage) Page;
            prepared->physical = physical;
        } else {
            // A zero-ref descriptor still indexed during final retirement cannot
            // be resurrected. The separate cache loan keeps the PFN alive.
            thread::yield();
        }
    }
}

bool cached(uint64_t physical) {
    auto& b = bucket(physical);
    LockedIrq lock(b.lock);
    auto* node = b.frames.find(physical);
    return node && static_cast<Page*>(node->object)->cache_pin.physical();
}

State state(Page& page) {
    return __atomic_load_n(&page.phase, __ATOMIC_ACQUIRE);
}

uint64_t resident(Page& page) {
    LockedIrq lock(page.lock);
    return page.phase == State::resident ? page.physical : 0;
}

bool pin(Page& page, bool acquire) {
    LockedIrq lock(page.lock);
    if (acquire) {
        if (page.phase != State::resident)
            return false;
        if (page.pins == UINT32_MAX)
            debug::panic("owned-pages", "pin overflow");
        retain(page);
        ++page.pins;
    } else {
        if (!page.pins)
            debug::panic("owned-pages", "pin underflow");
        --page.pins;
    }
    return true;
}

bool pin(uint64_t physical) {
    return pin(borrow(physical), true);
}

bool pinned(uint64_t physical) {
    auto ref = reference(physical);
    if (!ref)
        return false;
    LockedIrq lock(ref.get()->lock);
    return ref.get()->pins != 0;
}

bool seal_shadow(uint64_t physical) {
    if (!memory::protect_shadow_backing({physical}, true))
        return false;
    auto& page = borrow(physical);
    LockedIrq lock(page.lock);
    page.shadow = true;
    page.kind = Kind::wired;
    return true;
}

bool exclusive(uint64_t physical) {
    auto& page = borrow(physical);
    LockedIrq lock(page.lock);
    if (page.phase != State::resident || page.cache_pin || page.pins)
        return false;
    // Logical leases (fault waiters/observers) do not read resident bytes. Only
    // another alias or a residency/content pin requires a private COW copy.
    return page.kind == Kind::anonymous ? page.mapping_count == 1
                                        : __atomic_load_n(&page.references, __ATOMIC_ACQUIRE) == 1;
}

bool map(Page& page, Space& space, uintptr_t address, bool pageable, bool* blocked) {
    if (page.cache_pin)
        return true; // Canonical loans use the existing cache reverse-map registry.
    Mapping* prepared = nullptr;
    for (;;) {
        bool done = false, busy = false;
        {
            LockedIrq lock(page.lock);
            if (page.cache_pin)
                done = true;
            else if (page.phase == State::isolating || page.phase == State::restoring)
                busy = true;
            else {
                Mapping* record = !page.first.space ? &page.first : prepared;
                if (record) {
                    *record = {&space, address & ~uintptr_t(4095), page.aliases, nullptr};
                    page.aliases = record;
                    ++page.mapping_count;
                    if (record == prepared)
                        prepared = nullptr;
                    if (!pageable || page.shadow)
                        page.kind = Kind::wired;
                    else if (page.kind == Kind::unclassified)
                        page.kind = Kind::anonymous;
                    done = true;
                }
            }
        }
        if (done || busy) {
            if (busy && blocked)
                *blocked = true;
            memory::deallocate(prepared);
            return done;
        }
        prepared = allocate_mapping();
        if (!prepared)
            return false;
    }
}

bool map(uint64_t physical, Space& space, uintptr_t address, bool pageable, bool* blocked) {
    return map(borrow(physical), space, address, pageable, blocked);
}

void unmap(Page& page, Space& space, uintptr_t address) {
    if (page.cache_pin)
        return; // Immutable for this descriptor's lifetime, which caller already owns.
    Mapping* retired = nullptr;
    {
        LockedIrq lock(page.lock);
        if (page.cache_pin)
            return;
        auto** link = &page.aliases;
        address &= ~uintptr_t(4095);
        while (*link && ((*link)->space != &space || (*link)->address != address))
            link = &(*link)->next;
        if (!*link)
            debug::panic("owned-pages", "missing owned alias");
        auto* mapping = *link;
        *link = mapping->next;
        --page.mapping_count;
        if (page.phase == State::isolating) {
            mapping->space = nullptr;
            mapping->retired_next = page.retired;
            page.retired = mapping;
        } else if (mapping == &page.first)
            page.first = {};
        else
            retired = mapping;
    }
    memory::deallocate(retired);
}

void unmap(uint64_t physical, Space& space, uintptr_t address) {
    unmap(borrow(physical), space, address);
}

void unmap_and_release(uint64_t physical, Space& space, uintptr_t address) {
    auto& page = borrow(physical);
    unmap(page, space, address);
    release(page);
}

void unpin(uint64_t physical) {
    auto& page = borrow(physical);
    (void)pin(page, false);
    release(page);
}

Info inspect(Page& page) {
    LockedIrq lock(page.lock);
    return {page.identity,      __atomic_load_n(&page.references, __ATOMIC_RELAXED),
            page.mapping_count, page.pins,
            page.kind,          page.phase};
}

bool inspect(uint64_t physical, Info& info) {
    auto ref = reference(physical);
    if (!ref)
        return false;
    info = inspect(*ref);
    --info.references; // Exclude this observational lease, as in the physical API.
    return true;
}

bool mapped(uint64_t physical, const Space& space, uintptr_t address) {
    auto ref = reference(physical);
    if (!ref)
        return false;
    LockedIrq lock(ref.get()->lock);
    for (auto* m = ref.get()->aliases; m; m = m->next)
        if (m->space == &space && m->address == (address & ~uintptr_t(4095)))
            return true;
    return false;
}

uint64_t entry(Page& page) {
    // The protected PTE itself owns this descriptor, so pointer reuse cannot
    // occur until all tokens and in-flight leases retire. No user-supplied token.
    constexpr uint64_t low = (uint64_t(1) << 48) - 1;
    return Entry::encode(uintptr_t(&page) & low);
}

Page* entry_page(uint64_t value) {
    const auto locator = Entry::locator(value);
    if (locator >= (uint64_t(1) << 48) || !(locator & (uint64_t(1) << 47)) || (locator & 15))
        return nullptr;
    return reinterpret_cast<Page*>(uintptr_t(locator | 0xffff000000000000ull));
}

void wait(Page& page) {
    changed[page.identity % 64].wait(
        [](void* p) {
            const auto phase = state(*static_cast<Page*>(p));
            return phase != State::isolating && phase != State::restoring;
        },
        &page);
}

Ref next(Scan& scan) {
    // Even zero-ref descriptors awaiting index removal consume a bounded visit.
    // Drop the index lock between visits so their final owners can make progress.
    for (unsigned work = 0; scan.bucket < 64 && work < 64; ++work) {
        auto& b = buckets[scan.bucket];
        LockedIrq lock(b.lock);
        if (auto* node = b.frames.lower_bound(scan.physical)) {
            scan.physical = uint64_t(node->key) + 4096;
            auto& page = *static_cast<Page*>(node->object);
            if (try_retain(page))
                return Ref(&page);
        } else {
            ++scan.bucket;
            scan.physical = 0;
        }
    }
    return {};
}

bool cold(Page& page, uint64_t now, uint64_t interval) {
    LockedIrq lock(page.lock);
    return page.phase == State::resident && now >= page.retry_ns &&
           now - page.young_ns >= interval * (1 + page.refaults);
}

void young(Page& page, uint64_t now) {
    LockedIrq lock(page.lock);
    page.young_ns = now;
}

void backoff(Page& page, uint64_t until) {
    LockedIrq lock(page.lock);
    page.retry_ns = until;
}

void shared(Page& page, bool pageable) {
    LockedIrq lock(page.lock);
    page.kind = pageable ? Kind::shared : Kind::wired;
}

bool isolate(Page& page, uint64_t* physical) {
    LockedIrq lock(page.lock);
    if ((page.kind != Kind::anonymous && page.kind != Kind::shared) ||
        page.phase != State::resident || page.pins ||
        (page.kind == Kind::anonymous && !page.mapping_count) ||
        __atomic_load_n(&page.references, __ATOMIC_ACQUIRE) <= page.mapping_count)
        return false;
    if (physical)
        *physical = page.physical;
    __atomic_store_n(&page.phase, State::isolating, __ATOMIC_RELEASE);
    return true;
}

unsigned snapshot(Page& page, Cursor& cursor, Alias* output, unsigned capacity, bool& stale) {
    LockedIrq lock(page.lock);
    if (page.phase != State::isolating)
        debug::panic("owned-pages", "snapshot outside isolation");
    if (!cursor.started) {
        cursor.next = page.aliases;
        cursor.started = true;
    }
    unsigned count = 0, scanned = 0;
    auto* node = static_cast<Mapping*>(cursor.next);
    while (node && scanned++ < capacity) {
        if (node->space) {
            auto references = __atomic_load_n(&node->space->references, __ATOMIC_ACQUIRE);
            bool retained = false;
            while (references && references != UINT32_MAX) {
                if (__atomic_compare_exchange_n(&node->space->references, &references,
                                                references + 1, false, __ATOMIC_ACQ_REL,
                                                __ATOMIC_ACQUIRE)) {
                    retained = true;
                    break;
                }
            }
            if (retained)
                output[count++] = {node->space, node->address};
            else
                stale = true;
        }
        node = node->next;
    }
    cursor.next = node;
    return count;
}

void abandon(Page& page) {
    finish(page, State::resident);
}

bool compressed(Page& page, vm::compressed::Handle* handle) {
    uint64_t physical;
    {
        LockedIrq lock(page.lock);
        if (page.phase != State::isolating || page.pins ||
            __atomic_load_n(&page.references, __ATOMIC_ACQUIRE) <= page.mapping_count)
            return false;
        physical = page.physical;
    }
    remove_physical(page, physical);
    if (!memory::pages.release(physical))
        debug::panic("owned-pages", "compressed PFN retirement failed");
    {
        LockedIrq lock(page.lock);
        page.physical = 0;
        page.encoded = handle;
        page.compressed_ns = clock::now();
    }
    finish(page, State::compressed);
    return true;
}

vm::compressed::Handle* begin_restore(Page& page) {
    LockedIrq lock(page.lock);
    if (page.phase != State::compressed)
        return nullptr;
    __atomic_store_n(&page.phase, State::restoring, __ATOMIC_RELEASE);
    vm::compressed::retain(page.encoded);
    return page.encoded;
}

void finish_restore(Page& page, uint64_t physical) {
    insert_physical(page, physical);
    vm::compressed::Handle* retired;
    {
        LockedIrq lock(page.lock);
        if (page.phase != State::restoring || page.physical)
            debug::panic("owned-pages", "restore outside operation");
        page.physical = physical;
        const auto now = clock::now();
        if (now - page.compressed_ns < 1000000000 && page.refaults < 8)
            ++page.refaults;
        else if (page.refaults)
            --page.refaults;
        page.young_ns = now;
        retired = page.encoded;
        page.encoded = nullptr;
    }
    finish(page, State::resident);
    vm::compressed::release(retired);
}

void abandon_restore(Page& page) {
    finish(page, State::compressed);
}

#if TUNIX_SELF_TESTS
void test_alias_budget(size_t budget) {
    alias_budget = budget;
}
#endif
}
