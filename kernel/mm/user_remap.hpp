// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Internal VM operations. Exclusive topology stabilizes PTE ownership across
// prepare, invalidation and commit. Only populated subtrees incur work.
namespace {
class Relocation {
    Space& space_;
    const uintptr_t begin_, destination_;
    uintptr_t prepared_;

    uintptr_t target(uintptr_t source) const {
        return destination_ + (source - begin_);
    }

public:
    Relocation(Space& space, uintptr_t begin, uintptr_t destination)
        : space_(space), begin_(begin), destination_(destination), prepared_(begin) {}

    /// The old tree remains the rollback log until every occupied leaf has a
    /// destination table and any conflicting compressor snapshot has drained.
    long prepare(size_t bytes) {
        long result = 0;
        visit_leaves(space_, begin_, begin_ + bytes, true, [&](auto at, auto*, auto value) {
            if (result)
                return;
            if (!leaf(space_, target(at), true))
                result = -TU_ENOMEM;
            else if (value != image_evicted &&
                     !owned::prepare_move(owned::entry_page(value), value & address_mask))
                result = -TU_EAGAIN;
            else
                prepared_ = at + 4096;
        });
        return result;
    }

    ~Relocation() {
        visit_leaves(space_, begin_, prepared_, true, [&](auto at, auto*, auto value) {
            if (value != image_evicted)
                owned::finish_move(owned::entry_page(value), value & address_mask, space_, at, at);
        });
    }

    void commit() {
        Invalidation changed;
        visit_leaves(space_, begin_, prepared_, true, [&](auto at, auto* entry, auto value) {
            auto* next = leaf(space_, target(at));
            if (*next)
                debug::panic("user-vm", "relocation target in use");
            auto* token = owned::entry_page(value);
            if (token || value == image_evicted) {
                *entry = 0;
                if (token)
                    owned::finish_move(token, 0, space_, at, target(at));
                *next = value;
                return;
            }
            // Stage the exact PTE (including PKU, NX, COW and A/D state).
            // Old inactive leaves retain their bit. No new mapping becomes
            // accessible until stale translations have been acknowledged.
            const auto original =
                __atomic_exchange_n(entry, (value & address_mask) | inactive, __ATOMIC_ACQ_REL);
            __atomic_store_n(next, original & ~present, __ATOMIC_RELEASE);
            changed.add(at);
        });
        // Keep destination PTEs nonpresent until every CPU has retired the
        // old translations. Only then can the pager follow the new addresses.
        changed.complete(space_);
        visit_leaves(space_, begin_, prepared_, false, [&](auto at, auto* entry, auto value) {
            auto* next = leaf(space_, target(at));
            *entry = 0;
            owned::finish_move(nullptr, value & address_mask, space_, at, target(at));
            if (!(*next & inactive))
                __atomic_fetch_or(next, present, __ATOMIC_RELEASE);
        });
        prepared_ = begin_;
    }
};
}

long remap(Space& space, uintptr_t address, size_t old_bytes, size_t new_bytes, uint64_t flags,
           uintptr_t destination) {
    const bool fixed = flags & TU_MREMAP_FIXED;
    if ((flags & ~uint64_t(TU_MREMAP_MAYMOVE | TU_MREMAP_FIXED)) ||
        (fixed && !(flags & TU_MREMAP_MAYMOVE)) || !old_bytes || !new_bytes ||
        old_bytes > top - bottom || new_bytes > top - bottom)
        return -TU_EINVAL;
    old_bytes = (old_bytes + 4095) & ~size_t(4095);
    new_bytes = (new_bytes + 4095) & ~size_t(4095);
    const auto end = address + old_bytes;
    if (!page_range(address, old_bytes) ||
        (fixed && (!page_range(destination, new_bytes) ||
                   (destination < end && address < destination + new_bytes))))
        return -TU_EINVAL;

    Guard guard(space, false, false, SpaceWait::publication);
    auto* region = space.regions.find(address);
    if (!region || region->end < end)
        return -TU_EFAULT;
    if (!replaceable(space, address, end))
        return -TU_EPERM;
    if (!fixed && new_bytes <= old_bytes) {
        if (new_bytes < old_bytes && has_residency_pin(space, address + new_bytes, end))
            return -TU_EBUSY;
        if (new_bytes < old_bytes &&
            !unmap_locked(space, address + new_bytes, old_bytes - new_bytes, false))
            return -TU_ENOMEM;
        return long(address);
    }
    const auto& backing = *region->backing;
    const auto offset = region->offset + (address - region->begin);
    if (new_bytes > old_bytes) {
        if (region->memory_lock != MemoryLock::unlocked || space.future_memory_lock)
            return -TU_EAGAIN;
        if (offset > INT64_MAX || new_bytes > INT64_MAX - offset)
            return -TU_EOVERFLOW;
        if (backing.shared && !backing.beyond_eof &&
            offset + new_bytes > ((shared_size(*backing.shared) + 4095) & ~size_t(4095)))
            return -TU_EINVAL;
    }
    const auto arena = backing.arena == Arena::none ? Arena::mapping : backing.arena;
    if (!fixed) {
        if (region->end == end && valid_range(address, new_bytes) &&
            !space.regions.first_overlap(end, address + new_bytes)) {
            space.regions.remove(region->begin);
            region->end = address + new_bytes;
            insert_region(space, *region);
            ++space.generation;
            return long(address);
        }
        if (!(flags & TU_MREMAP_MAYMOVE))
            return -TU_ENOMEM;
        destination = 0;
        if (new_bytes >= pmd::bytes && backing.anonymous && !space.thp_disabled)
            destination = find_mapping(space, 0, new_bytes, arena, pmd::bytes);
        if (!destination)
            destination = find_mapping(space, 0, new_bytes, arena);
        if (!destination)
            return -TU_ENOMEM;
    } else if (!replaceable(space, destination, destination + new_bytes)) {
        return -TU_EPERM;
    }

    // Keep existing keys stable on in-place growth and prefix-preserving
    // shrink. A move changes the identity of both source and target ranges.
    if (has_residency_pin(space, address, end) ||
        (fixed && has_residency_pin(space, destination, destination + new_bytes)))
        return -TU_EBUSY;
    const auto transfer = old_bytes < new_bytes ? old_bytes : new_bytes;
    RegionSplits source(space, address, end);
    RegionSplits tail(space, transfer < old_bytes ? address + transfer : 0, 0);
    if (!source.prepare() || !tail.prepare())
        return -TU_ENOMEM;
    pmd::split(space, address, end);
    Relocation move(space, address, destination);
    if (auto error = move.prepare(transfer))
        return error;
    source.commit();
    tail.commit();
    // The destination can include the remainder of the original region.
    // Isolate the source first so no saved region pointer spans that cut.
    if (fixed && space.regions.first_overlap(destination, destination + new_bytes) &&
        !unmap_locked(space, destination, new_bytes, false)) {
        coalesce(space, address, end);
        return -TU_ENOMEM;
    }
    if (transfer < old_bytes &&
        !unmap_locked(space, address + transfer, old_bytes - transfer, false))
        debug::panic("user-vm", "prepared relocation tail lost");
    move.commit();
    region = space.regions.remove(address);
    region->begin = destination;
    region->end = destination + new_bytes;
    insert_region(space, *region);
    if (backing.arena != Arena::none && address < space.layout[arena].next)
        space.layout[arena].next = address;
    ++space.generation;
    return long(destination);
}

long mincore(Space& space, uintptr_t address, size_t bytes, uintptr_t output) {
    if (address & 4095)
        return -TU_EINVAL;
    if (!bytes)
        return 0;
    if (!valid_range(address, bytes))
        return -TU_ENOMEM;
    size_t pages = (bytes + 4095) / 4096;
    if (!valid_range(output, pages))
        return -TU_EFAULT;
    while (pages) {
        // Bound topology hold time independently of the requested span.
        uint8_t sample[256];
        const auto count = pages < sizeof(sample) ? pages : sizeof(sample);
        {
            Guard guard(space, true);
            for (size_t i = 0; i < count; ++i, address += 4096) {
                auto* region = space.regions.find(address);
                if (!region)
                    return -TU_ENOMEM;
                PageGuard page(space, address);
                sample[i] = leaf_resident(space, address);
                const auto& backing = *region->backing;
                // Probe other mappings' cache activity only through a
                // write-authorized shared file description. Never heat LRU.
                if (!sample[i] && backing.file_shared && (backing.file_allowed & write))
                    sample[i] = cache::resident(*backing.page_cache,
                                                (address - region->begin + region->offset) / 4096);
                if (!sample[i] && backing.shared && region->kind == RegionKind::ordinary) {
                    const auto index = (address - region->begin + region->offset) / 4096;
                    auto& domain = region->backing->shared->domain(index);
                    if (!domain.lock.lock())
                        debug::panic("shared-vm", "mincore without thread");
                    if (auto* slot = domain.find(index))
                        sample[i] = owned::resident(*slot->page) != 0;
                    domain.lock.unlock();
                }
            }
        }
        if (!copy_to(space, output, sample, count))
            return -TU_EFAULT;
        output += count;
        pages -= count;
    }
    return 0;
}
