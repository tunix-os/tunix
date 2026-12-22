// Anonymous and pageable shared-memory VM policy. Included in user_memory.cpp to keep topology,
// backing and raw leaf helpers private to the mapping implementation.
namespace thp {
constexpr size_t page_size = memory::page_size;
constexpr unsigned large_order = memory::PageAllocator::span_order;
constexpr size_t large_pages = pmd::bytes / page_size;

bool shareable(const Backing& backing) {
    return backing.shared_writes() && backing.shared->pageable;
}

// A writable PT_LOAD may end with many pages of BSS. Keep the image
// lease and all of its replacement and permission restrictions. Only full
// pages past the last source byte can fault as private zero-filled storage.
// r.offset is essential after mprotect or madvise has split the segment.
bool zero_fill(const Region& r, uintptr_t start) {
    const auto& backing = *r.backing;
    return backing.anonymous ||
           ((r.permissions & write) && backing.image.size() && start >= r.begin &&
            r.offset + (start - r.begin) >= backing.page_offset + backing.file_bytes);
}

bool eligible(const Space& space, const Region& r, uintptr_t first,
              bool explicit_collapse = false) {
    if (space.thp_disabled == 1 ||
        (space.thp_disabled && !explicit_collapse && r.huge != HugePolicy::encourage) ||
        r.huge == HugePolicy::exclude || r.kind != RegionKind::ordinary ||
        (!zero_fill(r, first) && !shareable(*r.backing)) || r.code != CodeState::none ||
        !r.permissions || (r.permissions & execute) || r.memory_lock != MemoryLock::unlocked ||
        r.lock_publication)
        return false;
    const auto mode = tuning::get(tuning::thp_enabled);
    return explicit_collapse || mode == 2 || (mode && r.huge == HugePolicy::encourage);
}

bool headroom(size_t frames) {
    // Optional allocations never raid the ordinary fault or pageout reserve.
    return memory::pages.free_pages() > tuning::get(tuning::cache_free_pages) + 2 * frames;
}

#include "user_compaction.hpp"

// Never infer a dense mapping from its virtual size. A caller's explicit
// advice permits first-touch allocation anywhere inside a span. Automatic
// faults require local evidence of a sequential stream at a run boundary.
unsigned fault_order(const Space& space, const Region& r, uintptr_t fault) {
#if TUNIX_SELF_TESTS
    if (frame_budget != SIZE_MAX)
        return 0;
#endif
    const uintptr_t at = fault & ~(page_size - 1);
    if (r.end - r.begin == page_size || !eligible(space, r, at))
        return 0;
    const unsigned small = tuning::get(tuning::thp_small_order);
    const auto boundary = small ? page_size << small : pmd::bytes;
    if (r.end - r.begin < boundary)
        return 0;
    const bool hinted = r.huge == HugePolicy::encourage;
    if (!hinted && ((at & (boundary - 1)) || at < r.begin + 2 * page_size ||
                    !(pmd::translation(space.root, at - page_size) & present) ||
                    !(pmd::translation(space.root, at - 2 * page_size) & present)))
        return 0;
    // An explicit hint can start partway through a candidate. In that
    // case the start must also be eligible, including the file/BSS cut.
    const auto fits = [&](size_t length) {
        const auto first = at & ~(length - 1);
        return first >= r.begin && first + length <= r.end &&
               (first == at || ((zero_fill(r, first) || shareable(*r.backing)) &&
                                !pmd::translation(space.root, first)));
    };
    if ((hinted || !(at & pmd::mask)) && tuning::get(tuning::thp_pmd_fault) && fits(pmd::bytes))
        return large_order;
    return small && fits(boundary) ? small : 0;
}

// Physical ownership and descriptor preparation are fallible and independent
// of VM topology. Unclassified pages cannot be isolated by the pager. Once
// mapped, the topology writer keeps withdrawal out until publication ends.
class Prepared {
    uint64_t first_ = 0;
    size_t count_ = 0;

public:
    Prepared() = default;
    Prepared(const Prepared&) = delete;
    Prepared& operator=(const Prepared&) = delete;

    bool prepare(unsigned order, bool advised, workload::Controller* owner = nullptr,
                 unsigned charge = workload::ordinary) {
        memory::Folio run(order);
        if (!run) {
            if (order == large_order && retry_extent(advised)) {
                memory::Folio retry(order);
                return retry && initialize(retry, owner, charge);
            }
            return false;
        }
        return initialize(run, owner, charge);
    }

    bool initialize(memory::Folio& run, workload::Controller* owner, unsigned charge) {
        // One atomic admission per extent. Each constituent page can later
        // retire independently through ordinary COW, compression or unmap.
        if (!workload::reserve_memory(owner, run.size() * page_size, charge, run.size()))
            return false;
        first_ = run.physical();
        __builtin_memset(table(first_), 0, run.size() * page_size);
        while (run) {
            if (!owned::create(run.physical(), owner, charge, true)) {
                workload::release_memory(owner, run.size() * page_size, charge, run.size());
                return false;
            }
            run.take();
            ++count_;
        }
        return true;
    }

    ~Prepared() {
        while (count_)
            release_frame(first_ + --count_ * page_size);
    }

    uint64_t physical(size_t i) const {
        return first_ + i * page_size;
    }

    // Consume the next unclassified page before exposing it to the
    // shared pager. A descriptor lease survives a subsequent PFN eviction.
    owned::Ref take() {
        auto page = owned::reference(first_);
        release_frame(first_);
        first_ += page_size;
        --count_;
        return page;
    }

    // Each new page supplies its own first alias, so this step cannot
    // allocate. No fallible operations remain once the first alias is visible.
    void attach(Space& space, uintptr_t base, const Region& region) {
        for (size_t i = 0; i < count_; ++i)
            if (!map_frame(physical(i), space, base + i * page_size, region))
                debug::panic("thp", "private first alias");
        count_ = 0;
    }
};

uint64_t flags(const Region& region) {
    return present | user | nx | ((region.permissions & write) ? writable : 0) |
           (uint64_t(region.protection_key) << 59);
}

// A weak FIFO coalesces adjacent dense ranges per address space. It never
// prolongs the life of an exited process, and a sparse VA jump does not
// create a queue of empty ranges. The page daemon handles one span per turn.
SpinLock pending_lock;
Space* pending = nullptr;
Space** tail = &pending;

void detach(Space& space) {
    if (!space.promotion_link)
        return;
    if (space.promotion_next)
        space.promotion_next->promotion_link = space.promotion_link;
    else
        tail = space.promotion_link;
    *space.promotion_link = space.promotion_next;
    space.promotion_link = nullptr;
    space.promotion_next = nullptr;
}

void cancel(Space& space) {
    LockedIrq lock(pending_lock);
    detach(space);
}

void enqueue(Space& space) {
    space.promotion_link = tail;
    *tail = &space;
    tail = &space.promotion_next;
}

void consider(Space& space, const Region& region, uintptr_t last) {
    if ((last & pmd::mask) != pmd::mask || !tuning::get(tuning::thp_background) ||
        (last & ~pmd::mask) < region.begin || !eligible(space, region, last & ~pmd::mask))
        return;
    const auto base = last & ~pmd::mask;
    if (space.huge.find(base) || !(pmd::translation(space.root, base) & present))
        return;
    LockedIrq lock(pending_lock);
    if (!space.promotion_link) {
        space.promotion_cursor = base;
        space.promotion_end = last + 1;
        enqueue(space);
    } else if (space.promotion_end == base) {
        space.promotion_end = last + 1;
    }
}

#include "user_shared_folios.hpp"

bool try_fault(Space& space, uintptr_t address, Backing& backing, uint64_t generation,
               unsigned order, bool advised, bool& missed) {
    const size_t count = size_t(1) << order;
    const auto base = address & ~(count * page_size - 1);
    if (backing.shared)
        return shared_fault(space, address, base, backing, generation, order, advised, missed);
    Prepared prepared;
    if (!headroom(count) || !prepared.prepare(order, advised, space.budget())) {
        missed = true;
        memory::record(memory::Counter::folio_fallbacks);
        return false;
    }
    Guard guard(space);
    auto* region = space.regions.find(base);
    if (space.generation != generation || !region || region->backing != &backing ||
        base + count * page_size > region->end || !eligible(space, *region, base))
        return false;
    auto* slots = leaf(space, base, true);
    if (!slots)
        return false;
    for (size_t i = 0; i < count; ++i)
        if (slots[i])
            return false; // Never overwrite a racing fill, COW page or compressed locator.
    prepared.attach(space, base, *region);
    const auto permissions = flags(*region);
    for (size_t i = 0; i < count; ++i)
        __atomic_store_n(slots + i, prepared.physical(i) | permissions, __ATOMIC_RELEASE);
    space.page_count += count;
    memory::record(memory::Counter::zero_pages, count);
    if (order == large_order && pmd::promote(space, base)) {
        memory::record(memory::Counter::pmd_faults);
    } else {
        memory::record(memory::Counter::folio_faults);
        consider(space, *region, base + count * page_size - 1);
    }
    return true;
}

bool fault(Space& space, uintptr_t address, Backing& backing, uint64_t generation, unsigned order,
           bool advised) {
    bool missed = false;
    if (try_fault(space, address, backing, generation, order, advised, missed))
        return true;
    if (!missed || order != large_order)
        return false;
    // A fragmented large extent can still fund the small window containing
    // the fault. Retry only after backing preparation failed, never after a
    // publication race. The old charge and any partial run are now retired.
    const auto small = tuning::get(tuning::thp_small_order);
    return small && try_fault(space, address, backing, generation, small, advised, missed);
}

// Exclusive topology. A copied promotion requires exclusive, movable
// anonymous pages. A mapping that is already physically contiguous needs
// neither new data frames nor a byte copy.
long inspect(Space& space, uintptr_t base, bool explicit_collapse) {
    auto* region = space.regions.find(base);
    if (region && region->backing->file_source && explicit_collapse) {
        if (!file_pmd_eligible(space, *region, base, true))
            return -TU_EINVAL;
        return space.huge.find(base) || pmd::promote(space, base) ? 0 : -TU_EBUSY;
    }
    if (!region || region->end < base + pmd::bytes ||
        !eligible(space, *region, base, explicit_collapse))
        return -TU_EINVAL;
    if (space.huge.find(base))
        return 0;
    auto* slots = leaf(space, base);
    if (!slots)
        return -TU_EINVAL;
    if (pmd::promote(space, base))
        return 0;
    // A fragmented shared object needs a whole-object migration protocol.
    // Never copy its pages into a private replacement behind other aliases.
    if (region->backing->shared)
        return -TU_EBUSY;
    size_t pages = 0;
    for (size_t i = 0; i < large_pages; ++i) {
        const auto value = slots[i];
        if (explicit_collapse && !value)
            continue;
        if (!(value & present) || (value & borrowed) || !exclusive_frame(value & address_mask) ||
            resident_pinned(space, base + i * page_size))
            return -TU_EBUSY;
        ++pages;
    }
    return pages ? long(pages) : -TU_EINVAL;
}

// Migrate private bytes only after clearing write translations on *all* CPUs.
// The old PTEs hold the source PFNs through the acknowledgement. No VA
// lifetime, shared identity or wait key changes under an existing borrower.
long collapse(Space& space, uintptr_t base, bool explicit_collapse) {
    uint64_t generation;
    {
        Guard guard(space);
        const auto result = inspect(space, base, explicit_collapse);
        if (result <= 0)
            return result;
        generation = space.generation;
    }
    Prepared prepared;
    if (!headroom(large_pages) || !prepared.prepare(large_order, explicit_collapse))
        return -TU_ENOMEM;
    Guard guard(space);
    if (space.generation != generation)
        return -TU_EAGAIN;
    const auto count = inspect(space, base, explicit_collapse);
    if (count <= 0)
        return count;
    const auto& region = *space.regions.find(base);
    auto* slots = leaf(space, base);
    const auto holes = large_pages - count;
    auto* owner = space.budget();
    if (holes && !workload::reserve_memory(owner, holes * page_size, workload::ordinary, holes))
        return -TU_ENOMEM;
    prepared.attach(space, base, region);
    for (size_t i = 0; i < large_pages; ++i)
        if (slots[i])
            __atomic_fetch_and(slots + i, ~present, __ATOMIC_RELEASE);
    smp::shootdown(nullptr, 0, true, &space.active_cpus);
    const auto permissions = flags(region);
    for (size_t i = 0; i < large_pages; ++i) {
        const auto source = slots[i] & address_mask;
        const auto destination = prepared.physical(i);
        if (source) {
            copy(table(destination), table(source), page_size);
            owned::migrate_charge(source, destination);
            unmap_frame(source, space, base + i * page_size);
        } else if (owner) {
            owned::fund(destination, owner);
        }
        __atomic_store_n(slots + i, destination | permissions, __ATOMIC_RELEASE);
    }
    space.page_count += large_pages - count;
    memory::record(memory::Counter::folio_copies, count);
    if (!pmd::promote(space, base))
        return -TU_ENOMEM; // Still a valid, equivalent set of ordinary PTEs.
    memory::record(memory::Counter::folio_collapses);
    return 0;
}

void background() {
    defragment();
    Space* space;
    uintptr_t base;
    {
        LockedIrq lock(pending_lock);
        if (!(space = pending))
            return;
        detach(*space);
        if (!try_retain_mapped_space(*space))
            return;
        base = space->promotion_cursor;
        space->promotion_cursor += pmd::bytes;
        if (space->promotion_cursor < space->promotion_end)
            enqueue(*space);
    }
    if (tuning::get(tuning::thp_background) && headroom(large_pages))
        (void)collapse(*space, base, false);
    release_space(*space);
}
}
