// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Included in kernel::user beside the ordinary range operations.
/// Query or change huge-page policy for future faults. Existing mappings
/// keep their page sizes. A query takes no flags and returns the policy bits.
long thp_control(Space& space, bool set, uint64_t disable, uint64_t flags) {
    Guard lock(space, !set);
    if (!set)
        return disable || flags ? -TU_EINVAL : long(space.thp_disabled);
    if ((!disable && flags) || (flags & ~uint64_t(TU_PR_THP_DISABLE_EXCEPT_ADVISED)))
        return -TU_EINVAL;
    space.thp_disabled = disable ? unsigned(1 | flags) : 0;
    return 0;
}

namespace {
bool policy_advice(unsigned advice) {
    switch (advice) {
    case TU_MADV_NORMAL:
    case TU_MADV_SEQUENTIAL:
    case TU_MADV_RANDOM:
    case TU_MADV_DONTFORK:
    case TU_MADV_DOFORK:
    case TU_MADV_WIPEONFORK:
    case TU_MADV_KEEPONFORK:
    case TU_MADV_HUGEPAGE:
    case TU_MADV_NOHUGEPAGE:
        return true;
    default:
        return false;
    }
}

/// Caller owns exclusive topology. All VMA splits are funded before
/// demoting a leaf or altering the policy of the first region.
long apply_policy(Space& space, uintptr_t begin, uintptr_t end, unsigned advice) {
    RegionSplits splits(space, begin, end);
    if (!splits.prepare())
        return -TU_ENOMEM;
    if (advice != TU_MADV_HUGEPAGE && advice > TU_MADV_SEQUENTIAL)
        pmd::split(space, begin, end);
    splits.commit();
    for (auto* r = space.regions.lower_bound(begin); r && r->begin < end;
         r = space.regions.lower_bound(r->end)) {
        switch (advice) {
        case TU_MADV_DONTFORK:
        case TU_MADV_DOFORK:
            r->omit_fork = advice == TU_MADV_DONTFORK;
            break;
        case TU_MADV_WIPEONFORK:
        case TU_MADV_KEEPONFORK:
            r->wipe_fork = advice == TU_MADV_WIPEONFORK;
            break;
        case TU_MADV_HUGEPAGE:
        case TU_MADV_NOHUGEPAGE:
            r->huge = advice == TU_MADV_HUGEPAGE ? HugePolicy::encourage : HugePolicy::exclude;
            if (r->huge == HugePolicy::encourage) {
                auto base = (r->begin + pmd::mask) & ~pmd::mask;
                while (base + pmd::bytes <= r->end) {
                    const auto at = next_resident(space.root, 39, 0, base, r->end);
                    if (at == r->end || (at | pmd::mask) >= r->end)
                        break;
                    thp::consider(space, *r, at | pmd::mask);
                    base = (at | pmd::mask) + 1;
                }
            }
            break;
        default:
            r->pattern = advice;
        }
    }
    coalesce(space, begin, end);
    ++space.generation;
    return 0;
}

// Mark retired PFNs in the PTEs themselves. The second pass runs only
// after all CPUs have acknowledged withdrawal. Untouched holes cost no scan.
void discard_range(Space& space, uintptr_t begin, uintptr_t end, unsigned advice) {
    pmd::split(space, begin, end);
    Invalidation changed;
    bool retire = false;
    visit_leaves(space, begin, end, true, [&](auto at, auto* slot, auto value) {
        if (advice == TU_MADV_COLD) {
            if ((value & (present | accessed)) == (present | accessed)) {
                __atomic_fetch_and(slot, ~accessed, __ATOMIC_RELEASE);
                changed.add(at);
            }
        } else if (auto* page = owned::entry_page(value)) {
            *slot = 0;
            owned::unmap(*page, space, at);
            owned::release(*page);
            --space.paged_count;
        } else if (value == image_evicted) {
            *slot = 0;
        } else if (advice == TU_MADV_FREE && (value & present)) {
            // A store cancels lazy-free through the normal COW path, including
            // checked copies through the kernel's permanent direct map.
            const auto writable_region = space.regions.find(at)->permissions & write;
            const auto retained = (value & ~(writable | (1ull << 6) | accessed)) | lazy_free |
                                  (writable_region ? cow : 0);
            __atomic_store_n(slot, retained, __ATOMIC_RELEASE);
            changed.add(at);
        } else {
            __atomic_store_n(slot, (value & address_mask) | inactive | discarding,
                             __ATOMIC_RELEASE);
            changed.add(at);
            retire = true;
        }
    });
    changed.complete(space);
    if (retire)
        visit_leaves(space, begin, end, false, [&](auto at, auto* slot, auto value) {
            if (value & discarding) {
                *slot = 0;
                unmap_frame(value & address_mask, space, at);
                --space.page_count;
            }
        });
    ++space.generation;
}

// Target only pages in the range, and keep the logical descriptor across
// unlocked pager entry. File cache writeback stays with its canonical owner.
long page_out_range(Space& space, uintptr_t at, uintptr_t end) {
    auto* scratch = static_cast<vm::compressed::Scratch*>(
        memory::allocate(sizeof(vm::compressed::Scratch), alignof(vm::compressed::Scratch)));
    if (!scratch)
        return -TU_ENOMEM;
    while (at < end) {
        owned::Ref page;
        {
            Guard guard(space, true);
            at = next_resident(space.root, 39, 0, at, end);
            if (at == end)
                break;
            PageGuard domain(space, at);
            auto* region = space.regions.find(at);
            const auto value = *leaf(space, at);
            if (region && region->kind == RegionKind::ordinary &&
                region->memory_lock == MemoryLock::unlocked && (value & present) &&
                !(value & borrowed))
                page = owned::reference(value & address_mask);
        }
        if (page)
            (void)compress_owned_page(*page, *scratch, false);
        at += memory::page_size;
    }
    memory::deallocate(scratch);
    return 0;
}
}

long memory_advice(Space& space, uintptr_t address, size_t bytes, unsigned advice) {
    if (address & (memory::page_size - 1))
        return -TU_EINVAL;
    const bool policy = policy_advice(advice);
    const bool discard = advice == TU_MADV_DONTNEED || advice == TU_MADV_FREE;
    const bool prefault = advice == TU_MADV_POPULATE_READ || advice == TU_MADV_POPULATE_WRITE;
    if (!policy && !discard && !prefault && advice != TU_MADV_COLD && advice != TU_MADV_WILLNEED &&
        advice != TU_MADV_PAGEOUT && advice != TU_MADV_COLLAPSE)
        return -TU_EINVAL;
    if (!bytes)
        return 0;
    if (bytes > top - bottom || !valid_range(address, bytes))
        return -TU_ENOMEM;
    const auto end = address + ((bytes + 4095) & ~size_t(4095));
    {
        Guard guard(space, !(policy || discard || advice == TU_MADV_COLD));
        if (!space.regions.covered(address, end))
            return -TU_ENOMEM;
        // A private or shared mmap may opt out of fork. SysV attachments
        // have separate inherited accounting and must remain indivisible.
        if ((advice == TU_MADV_DONTFORK || advice == TU_MADV_DOFORK) &&
            !replaceable(space, address, end))
            return -TU_EINVAL;
        for (auto* region = space.regions.find(address); region && region->begin < end;
             region = space.regions.lower_bound(region->end)) {
            if (region->kind != RegionKind::ordinary || region->code != CodeState::none ||
                region->lock_publication)
                return -TU_EINVAL;
            if ((discard || advice == TU_MADV_PAGEOUT || advice == TU_MADV_COLD) &&
                region->memory_lock != MemoryLock::unlocked)
                return -TU_EINVAL;
            if ((advice == TU_MADV_FREE || advice == TU_MADV_WIPEONFORK ||
                 advice == TU_MADV_KEEPONFORK) &&
                !region->backing->anonymous)
                return -TU_EINVAL;
            if (prefault && (!(region->permissions & read) ||
                             (advice == TU_MADV_POPULATE_WRITE && !(region->permissions & write))))
                return -TU_EINVAL;
        }
        if (policy)
            return apply_policy(space, address, end, advice);
        if (discard || advice == TU_MADV_COLD) {
            if (discard && has_residency_pin(space, address, end))
                return -TU_EBUSY;
            discard_range(space, address, end, advice);
            return 0;
        }
    }
    if (advice == TU_MADV_WILLNEED)
        return advise_range(space, address, bytes, TU_FADV_WILLNEED);
    if (advice == TU_MADV_PAGEOUT)
        return page_out_range(space, address, end);
    if (advice == TU_MADV_COLLAPSE) {
        const auto first = (address + pmd::mask) & ~pmd::mask;
        if (first + pmd::bytes > end)
            return -TU_EINVAL;
        long last = 0;
        for (auto at = first; at + pmd::bytes <= end; at += pmd::bytes)
            if (const auto error = thp::collapse(space, at, true))
                last = error;
        return last;
    }
    for (auto at = address; at < end; at += memory::page_size) {
        const auto status = populate(space, at, advice == TU_MADV_POPULATE_WRITE, false, false);
        if (status != FaultResult::resolved)
            return status == FaultResult::allocation ? -TU_ENOMEM : -TU_EFAULT;
    }
    return 0;
}
