// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/resident_page.hpp>
#include <kernel/compression.hpp>
#include <kernel/object_index.hpp>
#include <kernel/file_cache.hpp>
#include <kernel/page_index.hpp>
#include <kernel/heap.hpp>
#include <kernel/folio.hpp>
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

// Only a VM-owned frame can outlive its PFN in compressed storage. The
// cache-backed variant uses the filesystem's reverse mappings instead.
struct Managed final : Page {
    Managed() : Page(Origin::vm) {}

    workload::Controller* controller = nullptr;
    Managed* previous = nullptr;
    Managed* next = nullptr;
    unsigned charge = 0;
    bool restoring_funded = false;
    ObjectNode index;
    uint64_t identity = 0;
    uint64_t young_ns = 0, retry_ns = 0, compressed_ns = 0;
    unsigned refaults = 0; ///< Cold generations and rejected-page backoff.
    Mapping first{};       ///< Single-alias pages need no separate membership allocation.
    Mapping* aliases = nullptr;
    Mapping* retired = nullptr; ///< Cursor-visible nodes freed after isolation traversal.
    unsigned mapping_count = 0; ///< Logical aliases, including nonpresent tokens/reservations.
    vm::compressed::Handle* encoded = nullptr; ///< Sole backing while compressed/restoring.
};

namespace {
Managed& managed(Page& page) {
    if (page.loan())
        debug::panic("owned-pages", "file page used as anonymous storage");
    return static_cast<Managed&>(page);
}

// Mapped cache frames are never anonymous compression candidates. Keep
// their dense PFNs in a sparse radix index so fault-around, unmap and
// compression scans do not each walk a tree of unrelated file mappings.
using Loans = cache::PageIndex<Page>;
constexpr unsigned bucket_count = 64;

// Low PFN bits already select a shard. Keep adjacent members of its
// cache-loan index adjacent in a radix node as well.
constexpr uint64_t loan_key(uint64_t physical) {
    return (physical >> 12) / bucket_count;
}

struct alignas(64) Bucket {
    SpinLock lock;
    ObjectIndex frames;
    Loans loans;

    Page* find(uint64_t physical) const {
        if (auto* page = loans.find(loan_key(physical)); page && page->physical == physical)
            return page;
        auto* node = frames.find(physical);
        return node ? static_cast<Page*>(node->object) : nullptr;
    }
};

Bucket buckets[bucket_count];
thread::WaitQueue changed[64];
uint64_t identities = 0;
#if TUNIX_SELF_TESTS
size_t alias_budget = SIZE_MAX;
size_t fail_descriptor = SIZE_MAX;
#endif

Bucket& bucket(uint64_t physical) {
    return buckets[(physical >> 12) % bucket_count];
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

// The bucket owns publication and final retirement of a cache loan.
// Keep reference zero invisible to prospective mappers. Dropping the
// cache pin and releasing any retired branches must happen after unlock.
bool detach_loan(Page& page, Bucket& bucket, Loans::Changes& retired) {
    const auto previous = __atomic_fetch_sub(&page.references, 1u, __ATOMIC_ACQ_REL);
    if (!previous)
        debug::panic("owned-pages", "cache loan reference underflow");
    if (previous != 1)
        return false;
    if (page.vm_pins || !bucket.loans.replace(page, nullptr, retired))
        debug::panic("owned-pages", "invalid cache loan retirement");
    return true;
}

// Borrow only when a protected PTE/object/pin already owns a logical reference.
Page& borrow(uint64_t physical) {
    auto& b = bucket(physical);
    LockedIrq lock(b.lock);
    auto* page = b.find(physical);
    if (!page)
        debug::panic("owned-pages", "missing physical owner");
    return *page;
}

void insert_locked(Bucket& b, Managed& page, uint64_t physical) {
    if (b.loans.find(loan_key(physical)) ||
        !b.frames.insert(page.index, physical, static_cast<Page*>(&page)))
        debug::panic("owned-pages", "physical owner collision");
}

void insert_physical(Managed& page, uint64_t physical) {
    auto& b = bucket(physical);
    LockedIrq lock(b.lock);
    insert_locked(b, page, physical);
}

void remove_physical(Managed& page, uint64_t physical) {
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
void finish(Managed& page, State phase) {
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

uint64_t Page::index_key() const {
    return loan_key(physical);
}

namespace {
// Link the new descriptors privately, then splice them into the reclaim
// ring in one short critical section, irrespective of the folio order.
void track(workload::ResidentSet& set, Managed& first, Managed& last, size_t count) {
    LockedIrq guard(set.lock);
    set.anonymous_count += count;
    first.previous = set.head ? set.head->previous : &last;
    last.next = set.head ? set.head : &first;
    first.previous->next = &first;
    last.next->previous = &last;
    if (!set.head)
        set.head = &first;
}

void track(Managed& page) {
    if (auto* set = workload::resident_set(page.controller))
        track(*set, page, page, 1);
}

void untrack(Managed& page) {
    if (auto* set = workload::resident_set(page.controller)) {
        LockedIrq guard(set->lock);
        --set->anonymous_count;
        if (set->head == &page)
            set->head = page.next == &page ? nullptr : page.next;
        page.previous->next = page.next;
        page.next->previous = page.previous;
        page.next = page.previous = nullptr;
    }
}

void mark_wired(Managed& page) {
    page.kind = Kind::wired;
    if (!(page.charge & workload::wired)) {
        if (!page.locked_maps)
            workload::wire_memory(page.controller, 4096);
        page.charge |= workload::wired;
    }
}
}

Ref next(workload::ResidentSet& set) {
    LockedIrq guard(set.lock);
    if (auto* page = set.head) {
        set.head = page->next;
        if (try_retain(*page))
            return Ref(page);
    }
    return {};
}

workload::Controller* owner(Page& page) {
    return page.loan() ? nullptr : managed(page).controller;
}

bool protected_from_reclaim(Page& page) {
    LockedIrq guard(page.lock);
    return workload::below_low(owner(page));
}

namespace {
uint64_t reserve_identities(size_t count) {
    const auto last = __atomic_add_fetch(&identities, count, __ATOMIC_RELAXED);
    if (last < count)
        debug::panic("owned-pages", "logical identity exhausted");
    return last - count + 1;
}

void initialize(Managed& page, uint64_t physical, workload::Controller* controller, unsigned charge,
                uint64_t identity, uint64_t young_ns) {
    page.controller = controller;
    page.charge = charge;
    page.physical = physical;
    page.young_ns = young_ns;
    page.identity = identity;
}
}

bool create(uint64_t physical, workload::Controller* controller, unsigned charge) {
    if (!physical || (physical & (memory::page_size - 1)))
        return false;
    auto* storage = memory::allocate(sizeof(Managed));
    if (!storage)
        return false;
    if (!workload::reserve_memory(controller, memory::page_size, charge)) {
        memory::deallocate(storage);
        return false;
    }
    auto& page = *new (storage) Managed;
    initialize(page, physical, controller, charge, reserve_identities(1), clock::now());
    insert_physical(page, physical);
    track(page);
    return true;
}

bool create_folio(memory::Folio& run, Page** pages, workload::Controller* controller,
                  unsigned charge) {
    const auto count = run.size();
    const auto bytes = count * memory::page_size;
    if (!count || !pages || !workload::reserve_memory(controller, bytes, charge, count))
        return false;
    // Nothing is indexed until all fallible work has finished. On failure
    // the folio can still return its entire physical extent in one operation.
    for (size_t i = 0; i < count; ++i) {
        void* storage = nullptr;
#if TUNIX_SELF_TESTS
        if (i != fail_descriptor)
#endif
            storage = memory::allocate(sizeof(Managed));
        if (!storage) {
            while (i) {
                auto& page = managed(*pages[--i]);
                page.~Managed();
                memory::deallocate(&page);
            }
            workload::release_memory(controller, bytes, charge, count);
            return false;
        }
        pages[i] = new (storage) Managed;
    }

    const auto base = run.take(count);
    __builtin_memset(reinterpret_cast<void*>(memory::direct_base + base), 0, bytes);
    const auto young = clock::now();
    const auto first = reserve_identities(count);
    auto* set = workload::resident_set(controller);
    for (size_t i = 0; i < count; ++i) {
        auto& page = managed(*pages[i]);
        if (set && i) {
            page.previous = &managed(*pages[i - 1]);
            page.previous->next = &page;
        }
        initialize(page, base + i * memory::page_size, controller, charge, first + i, young);
    }
    // PFNs one bucket_count apart share a shard. Publish each group under
    // its own lock. Even a full PMD adds only eight nodes per IRQ-off span.
    for (size_t i = 0; i < count && i < bucket_count; ++i) {
        auto& b = bucket(pages[i]->physical);
        LockedIrq guard(b.lock);
        for (size_t j = i; j < count; j += bucket_count)
            insert_locked(b, managed(*pages[j]), pages[j]->physical);
    }
    if (set)
        track(*set, managed(*pages[0]), managed(*pages[count - 1]), count);
    return true;
}

void fund(uint64_t physical, workload::Controller* controller) {
    auto& page = managed(borrow(physical));
    LockedIrq guard(page.lock);
    page.controller = controller;
    track(page);
}

void migrate_charge(uint64_t from, uint64_t to) {
    auto& source = managed(borrow(from));
    auto& destination = managed(borrow(to));
    LockedIrq guard(source.lock);
    if (!source.controller)
        return;
    // Snapshot readers pin the old descriptor. They cannot pass isolation
    // and the topology recheck before the old PTE is gone.
    untrack(source);
    // The new page is private to this preparation. Transfer the reservation
    // under the two page locks without a second physical index lookup.
    LockedIrq target(destination.lock);
    destination.charge = source.charge;
    destination.controller = source.controller;
    track(destination);
    source.controller = nullptr;
}

Ref reference(uint64_t physical) {
    auto& b = bucket(physical);
    LockedIrq lock(b.lock);
    if (auto* page = b.find(physical); page && try_retain(*page))
        return Ref(page);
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
    if (page.loan()) {
        Loans::Changes retired;
        {
            auto& b = bucket(page.physical);
            LockedIrq lock(b.lock);
            if (!detach_loan(page, b, retired))
                return;
        }
        cache::FramePin::return_loan(page);
        return;
    }
    const auto previous = __atomic_fetch_sub(&page.references, 1u, __ATOMIC_ACQ_REL);
    if (!previous)
        debug::panic("owned-pages", "reference underflow");
    if (previous != 1)
        return;
    if (page.vm_pins || page.phase == State::isolating || page.phase == State::restoring)
        debug::panic("owned-pages", "busy page at final release");
    const auto physical = page.physical;
    auto& owned = managed(page);
    if (owned.mapping_count || owned.retired)
        debug::panic("owned-pages", "live page at final release");
    if (physical)
        remove_physical(owned, physical);
    if (page.shadow && !memory::protect_shadow_backing({physical}, false))
        debug::panic("owned-pages", "shadow alias retirement failed");
    if (physical && !memory::pages.release(physical))
        debug::panic("owned-pages", "physical retirement failed");
    size_t bytes = 4096;
    if (owned.encoded) {
        bytes = vm::compressed::footprint(*owned.encoded);
        workload::compressed_memory(owned.controller, bytes, false);
    } else {
        untrack(owned);
    }
    workload::release_memory(owned.controller, bytes, owned.charge);
    vm::compressed::release(owned.encoded);
    owned.~Managed();
    memory::deallocate(&owned);
}

void release(uint64_t physical) {
    release(borrow(physical));
}

uint64_t adopt_cache(cache::FramePin&& pin) {
    const auto physical = pin.physical();
    if (!physical)
        return 0;
    auto& b = bucket(physical);
    Loans::Changes branches;
    auto& page = pin.owner();
    for (;;) {
        {
            LockedIrq lock(b.lock);
            if (auto* existing = b.loans.find(loan_key(physical))) {
                if (existing != &page || !try_retain(page))
                    debug::panic("owned-pages", "invalid existing cache owner");
                return physical;
            }
            if (b.frames.find(physical) || page.references)
                debug::panic("owned-pages", "cache owner collision");
            switch (b.loans.insert(page, branches)) {
            case Loans::Result::inserted:
                // One pin backs every reference until final retirement.
                __atomic_store_n(&page.references, 1u, __ATOMIC_RELEASE);
                pin.entry_ = nullptr;
                return physical;
            case Loans::Result::need_branch:
                break;
            case Loans::Result::exists:
                debug::panic("owned-pages", "cache publication collision");
            }
        }
        // Our short cache pin retains the PFN while the bucket is open.
        if (!branches.prepare())
            return 0;
    }
}

bool cached(uint64_t physical) {
    auto& b = bucket(physical);
    LockedIrq lock(b.lock);
    auto* page = b.loans.find(loan_key(physical));
    return page && page->physical == physical;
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
        if (page.vm_pins == UINT32_MAX)
            debug::panic("owned-pages", "pin overflow");
        retain(page);
        ++page.vm_pins;
    } else {
        if (!page.vm_pins)
            debug::panic("owned-pages", "pin underflow");
        --page.vm_pins;
    }
    return true;
}

bool pin(uint64_t physical) {
    return pin(borrow(physical), true);
}

void lock_mapping(uint64_t physical, bool acquire) {
    auto& page = borrow(physical);
    LockedIrq lock(page.lock);
    if (!page.loan() && (managed(page).charge & workload::wired))
        return;
    auto* payer = page.loan() ? cache::FramePin::loan_owner(page) : managed(page).controller;
    if (!payer)
        return;
    if (acquire) {
        if (!page.locked_maps++)
            workload::wire_memory(payer, 4096);
    } else {
        if (!page.locked_maps)
            debug::panic("owned-pages", "missing wired mapping");
        if (!--page.locked_maps)
            workload::wire_memory(payer, 4096, false);
    }
}

bool pinned(uint64_t physical) {
    auto ref = reference(physical);
    if (!ref)
        return false;
    LockedIrq lock(ref.get()->lock);
    return ref.get()->vm_pins != 0;
}

bool seal_shadow(uint64_t physical) {
    auto& page = borrow(physical);
    if (page.loan() || !memory::protect_shadow_backing({physical}, true))
        return false;
    LockedIrq lock(page.lock);
    page.shadow = true;
    mark_wired(managed(page));
    return true;
}

bool exclusive(uint64_t physical) {
    auto& page = borrow(physical);
    LockedIrq lock(page.lock);
    if (page.phase != State::resident || page.loan() || page.vm_pins)
        return false;
    // Logical leases (fault waiters/observers) do not read resident bytes. Only
    // another alias or a residency/content pin requires a private COW copy.
    return page.kind == Kind::anonymous ? managed(page).mapping_count == 1
                                        : __atomic_load_n(&page.references, __ATOMIC_ACQUIRE) == 1;
}

bool map(Page& frame, Space& space, uintptr_t address, bool pageable, bool* blocked) {
    if (frame.loan())
        return true; // Canonical loans use the existing cache reverse-map registry.
    auto& page = managed(frame);
    Mapping* prepared = nullptr;
    for (;;) {
        bool done = false, busy = false;
        {
            LockedIrq lock(page.lock);
            if (page.phase == State::isolating || page.phase == State::restoring)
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
                        mark_wired(page);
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

bool prepare_move(Page* token, uint64_t physical) {
    auto& page = token ? *token : borrow(physical);
    if (page.loan())
        return true;
    LockedIrq lock(page.lock);
    if (page.phase == State::isolating || page.vm_pins == UINT32_MAX)
        return false;
    // The PTE retains its reference. A restore may complete, but no new
    // compressor snapshot can observe the alias at its old address.
    ++page.vm_pins;
    return true;
}

void finish_move(Page* token, uint64_t physical, Space& space, uintptr_t from, uintptr_t to) {
    auto& page = token ? *token : borrow(physical);
    if (page.loan())
        return;
    LockedIrq lock(page.lock);
    if (!page.vm_pins || page.phase == State::isolating)
        debug::panic("owned-pages", "lost relocation pin");
    --page.vm_pins;
    if (from != to) {
        for (auto* alias = managed(page).aliases; alias; alias = alias->next) {
            if (alias->space == &space && alias->address == from) {
                alias->address = to;
                return;
            }
        }
        debug::panic("owned-pages", "missing relocation alias");
    }
}

void unmap(Page& frame, Space& space, uintptr_t address) {
    if (frame.loan())
        return; // Immutable for this descriptor's lifetime, which caller already owns.
    auto& page = managed(frame);
    Mapping* retired = nullptr;
    {
        LockedIrq lock(page.lock);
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
    // The PTE's reference lasts through the TLB acknowledgement. File
    // aliases need no per-page mapping removal. Look up and drop that
    // reference together, even for the last PTE in the last process.
    Page* page;
    Loans::Changes retired;
    {
        auto& b = bucket(physical);
        LockedIrq lock(b.lock);
        page = b.find(physical);
        if (!page)
            debug::panic("owned-pages", "missing mapping owner");
        if (page->loan() && !detach_loan(*page, b, retired))
            return;
    }
    if (page->loan())
        cache::FramePin::return_loan(*page);
    else {
        unmap(*page, space, address);
        release(*page);
    }
}

void unpin(uint64_t physical) {
    auto& page = borrow(physical);
    (void)pin(page, false);
    release(page);
}

Info inspect(Page& page) {
    LockedIrq lock(page.lock);
    const auto refs = __atomic_load_n(&page.references, __ATOMIC_RELAXED);
    if (page.loan())
        return {0, refs, 0, page.vm_pins, page.kind, page.phase};
    auto& m = managed(page);
    return {m.identity, refs, m.mapping_count, page.vm_pins, page.kind, page.phase};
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
    if (!ref || ref.get()->loan())
        return false;
    LockedIrq lock(ref.get()->lock);
    for (auto* m = managed(*ref).aliases; m; m = m->next)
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
    if (page.loan())
        return;
    changed[managed(page).identity % 64].wait(
        [](void* p) {
            const auto phase = state(*static_cast<Page*>(p));
            return phase != State::isolating && phase != State::restoring;
        },
        &page);
}

Ref next(Scan& scan) {
    // Even zero-ref descriptors awaiting index removal consume a bounded visit.
    // Drop the index lock between visits so their final owners can make progress.
    for (unsigned work = 0; scan.bucket < bucket_count && work < 64; ++work) {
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

bool cold(Page& frame, uint64_t now, uint64_t interval) {
    if (frame.loan())
        return false;
    auto& page = managed(frame);
    LockedIrq lock(page.lock);
    return page.phase == State::resident && now >= page.retry_ns &&
           now - page.young_ns >= interval * (1 + page.refaults);
}

void young(Page& frame, uint64_t now) {
    auto& page = managed(frame);
    LockedIrq lock(page.lock);
    page.young_ns = now;
}

void backoff(Page& frame, uint64_t until) {
    auto& page = managed(frame);
    LockedIrq lock(page.lock);
    page.retry_ns = until;
}

void shared(Page& page, bool pageable) {
    if (page.loan())
        debug::panic("owned-pages", "reclassifying cache frame");
    LockedIrq lock(page.lock);
    if (pageable)
        page.kind = Kind::shared;
    else
        mark_wired(managed(page));
}

bool isolate(Page& frame, uint64_t* physical) {
    if (frame.loan())
        return false;
    auto& page = managed(frame);
    LockedIrq lock(page.lock);
    if ((page.kind != Kind::anonymous && page.kind != Kind::shared) ||
        page.phase != State::resident || page.vm_pins ||
        (page.kind == Kind::anonymous && !page.mapping_count) ||
        __atomic_load_n(&page.references, __ATOMIC_ACQUIRE) <= page.mapping_count)
        return false;
    if (physical)
        *physical = page.physical;
    __atomic_store_n(&page.phase, State::isolating, __ATOMIC_RELEASE);
    return true;
}

unsigned snapshot(Page& frame, Cursor& cursor, Alias* output, unsigned capacity, bool& stale) {
    auto& page = managed(frame);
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

void abandon(Page& frame) {
    auto& page = managed(frame);
    finish(page, State::resident);
}

void relocate(Page& frame, uint64_t destination) {
    auto& page = managed(frame);
    uint64_t source;
    {
        LockedIrq lock(page.lock);
        if (page.phase != State::isolating || page.kind != Kind::anonymous ||
            page.mapping_count != 1 || page.vm_pins || !destination)
            debug::panic("owned-pages", "invalid relocation");
        source = page.physical;
    }
    remove_physical(page, source);
    {
        LockedIrq lock(page.lock);
        page.physical = destination;
    }
    insert_physical(page, destination);
    if (!memory::pages.release(source))
        debug::panic("owned-pages", "relocation retirement failed");
}

bool compressed(Page& frame, vm::compressed::Handle* handle) {
    if (frame.loan())
        return false;
    auto& page = managed(frame);
    uint64_t physical;
    {
        LockedIrq lock(page.lock);
        if (page.phase != State::isolating || page.vm_pins ||
            __atomic_load_n(&page.references, __ATOMIC_ACQUIRE) <= page.mapping_count)
            return false;
        physical = page.physical;
    }
    remove_physical(page, physical);
    if (!memory::pages.release(physical))
        debug::panic("owned-pages", "compressed PFN retirement failed");
    {
        LockedIrq lock(page.lock);
        untrack(page);
        const auto bytes = vm::compressed::footprint(*handle);
        workload::release_memory(page.controller, 4096 - bytes, page.charge, 0);
        workload::compressed_memory(page.controller, bytes, true);
        page.physical = 0;
        page.encoded = handle;
        page.compressed_ns = clock::now();
    }
    finish(page, State::compressed);
    return true;
}

vm::compressed::Handle* begin_restore(Page& frame) {
    if (frame.loan())
        return nullptr;
    auto& page = managed(frame);
    LockedIrq lock(page.lock);
    if (page.phase != State::compressed)
        return nullptr;
    __atomic_store_n(&page.phase, State::restoring, __ATOMIC_RELEASE);
    vm::compressed::retain(page.encoded);
    return page.encoded;
}

bool fund_restore(Page& frame) {
    auto& page = managed(frame);
    page.restoring_funded = workload::reserve_memory(
        page.controller, 4096 - vm::compressed::footprint(*page.encoded), page.charge, 0);
    return page.restoring_funded;
}

void finish_restore(Page& frame, uint64_t physical) {
    auto& page = managed(frame);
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
        workload::compressed_memory(page.controller, vm::compressed::footprint(*retired), false);
        page.restoring_funded = false;
        page.encoded = nullptr;
        track(page);
    }
    finish(page, State::resident);
    vm::compressed::release(retired);
}

void abandon_restore(Page& frame) {
    auto& page = managed(frame);
    if (page.restoring_funded) {
        workload::release_memory(page.controller, 4096 - vm::compressed::footprint(*page.encoded),
                                 page.charge, 0);
        page.restoring_funded = false;
    }
    finish(page, State::compressed);
}

#if TUNIX_SELF_TESTS
bool test_folio_batch() {
    memory::Folio run(2);
    if (!run)
        return false;
    const auto base = run.physical();
    Page* pages[4]{};
    fail_descriptor = 3;
    const bool failed = !create_folio(run, pages, nullptr, workload::ordinary);
    fail_descriptor = SIZE_MAX;
    if (!failed || run.physical() != base || run.size() != 4)
        return false;
    Info info;
    for (size_t i = 0; i < 4; ++i)
        if (inspect(base + i * memory::page_size, info))
            return false;
    if (!create_folio(run, pages, nullptr, workload::ordinary))
        return false;
    bool ok = !run;
    uint64_t last = 0;
    for (auto* page : pages) {
        const auto state = inspect(*page);
        ok &= state.identity > last && state.references == 1 && state.kind == Kind::unclassified;
        last = state.identity;
        release(*page);
    }
    return ok;
}

void test_alias_budget(size_t budget) {
    alias_budget = budget;
}
#endif
}
