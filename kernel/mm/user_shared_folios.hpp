// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/// Shared faults publish ordinary per-page object slots. A producer can
/// allocate one aligned run. Other VAs and processes map those same pages
/// without assuming the producer retained a PMD or is even alive.
bool shared_fault(Space& space, uintptr_t address, uintptr_t base, Backing& backing,
                  uint64_t generation, unsigned order, bool advised, bool& missed) {
    auto& object = *backing.shared;
    const auto count = size_t(1) << order;
    size_t first;
    bool allocate;
    {
        Guard guard(space, true);
        auto* region = space.regions.find(base);
        if (space.generation != generation || !region || region->backing != &backing ||
            !eligible(space, *region, base) || base + count * page_size > region->end)
            return false;
        first = (region->offset + base - region->begin) / page_size;
        if ((first & (count - 1)) || first + count > shared_size(object) / page_size)
            return false;
        auto& domain = object.domain(first);
        if (!domain.lock.lock())
            debug::panic("shared-vm", "folio lookup outside thread");
        allocate = !domain.find(first);
        domain.lock.unlock();
    }
    Prepared run;
    if (allocate &&
        (!headroom(count) || !run.prepare(order, advised, object.controller, workload::ipc))) {
        missed = true;
        memory::record(memory::Counter::folio_fallbacks);
        return false;
    }

    Guard guard(space);
    auto* region = space.regions.find(base);
    if (space.generation != generation || !region || region->backing != &backing ||
        !eligible(space, *region, base) || base + count * page_size > region->end ||
        first + count > shared_size(object) / page_size ||
        __atomic_load_n(&object.resizing, __ATOMIC_ACQUIRE))
        return false;
    auto* slots = leaf(space, base, true);
    if (!slots || space.huge.find(base & ~pmd::mask))
        return false;

    // Only one domain at a time. A concurrent mapper can win any individual
    // slot. Keep that page, even at the cost of a fragmented extent. Unfilled
    // slots (pressure or compressed pages) remain ordinary lazy faults.
    size_t fresh = 0, mapped = 0;
    for (size_t i = 0; i < count; ++i) {
        auto candidate = allocate ? run.take() : owned::Ref{};
        if (slots[i])
            continue;
        const auto index = first + i;
        auto& domain = object.domain(index);
        auto* storage = candidate ? metadata(sizeof(SharedPage)) : nullptr;
        owned::Ref page;
        owned::Pin pin;
        if (!domain.lock.lock())
            debug::panic("shared-vm", "folio publication outside thread");
        if (auto* slot = domain.find(index)) {
            owned::retain(*slot->page);
            page = owned::Ref(slot->page);
            pin = owned::Pin(*page);
        } else if (storage && !__atomic_load_n(&object.resizing, __ATOMIC_ACQUIRE)) {
            page = static_cast<owned::Ref&&>(candidate);
            pin = owned::Pin(*page);
            owned::shared(*page, true);
            domain.insert(*new (storage) SharedPage{}, index, *page);
            storage = nullptr;
            ++fresh;
        }
        domain.lock.unlock();
        memory::deallocate(storage);
        if (!pin || !owned::map(*page, space, base + i * page_size, true))
            continue;
        owned::retain(*page);
        __atomic_store_n(slots + i, pin.physical() | flags(*region), __ATOMIC_RELEASE);
        ++mapped;
    }
    space.page_count += mapped;
    memory::record(memory::Counter::zero_pages, fresh);
    if (mapped && order == large_order && pmd::promote(space, base))
        memory::record(memory::Counter::shared_pmd);
    else if (mapped)
        memory::record(memory::Counter::shared_folio);
    return slots[(address - base) / page_size] & present;
}
