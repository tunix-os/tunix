// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Included by user_folios.hpp in the private THP policy namespace.
//
// Migrating a page preserves its descriptor, logical identity and COW state.
// Do not speculate about reachability of cache, shared, DMA or pinned bytes.
// A page table lock alone cannot establish generation-safe physical ownership.
bool move_private(uint64_t source) {
    auto page = owned::reference(source);
    uint64_t physical;
    if (!page || !owned::isolate(*page, &physical))
        return false;
    bool moved = false;
    const auto ownership = owned::inspect(*page);
    if (physical == source && ownership.kind == owned::Kind::anonymous && ownership.mappings == 1) {
        owned::Cursor cursor;
        owned::Alias alias;
        bool stale = false;
        if (owned::snapshot(*page, cursor, &alias, 1, stale)) {
            auto& space = *alias.space;
            const auto at = alias.address;
            {
                memory::Folio destination(0);
                Guard topology(space);
                auto* region = space.regions.find(at);
                auto* slot = leaf(space, at);
                if (destination && region && region->kind == RegionKind::ordinary &&
                    zero_fill(*region, at) && region->memory_lock == MemoryLock::unlocked &&
                    !region->lock_publication && !space.huge.find(at & ~pmd::mask) &&
                    !resident_pinned(space, at) && slot &&
                    (*slot & (address_mask | present | borrowed)) == (source | present)) {
                    const auto previous = __atomic_exchange_n(slot, uint64_t(0), __ATOMIC_ACQ_REL);
                    smp::shootdown(&at, 1, false, &space.active_cpus);
                    const auto target = destination.take();
                    copy(table(target), table(source), page_size);
                    owned::relocate(*page, target);
                    __atomic_store_n(slot, (previous & ~address_mask) | target, __ATOMIC_RELEASE);
                    memory::record(memory::Counter::folio_moved);
                    moved = true;
                }
            }
            release_space(space);
        }
    }
    owned::abandon(*page);
    return moved;
}

/// Coalesce failures. One scan quantum bounds the work of one fault/daemon
/// turn, not the physical address range or number of processes that can benefit.
bool compaction_requested;
bool compacting;

bool compact() {
    if (!headroom(large_pages) || __atomic_test_and_set(&compacting, __ATOMIC_ACQUIRE))
        return false;
    bool success = false;
    memory::PageAllocator::Fragment candidate;
    memory::record(memory::Counter::folio_compactions);
    if (memory::pages.isolate(candidate, large_pages, memory::PageAllocator::batch_capacity)) {
        bool progress = true;
        size_t offset = 0;
        for (auto word : candidate.occupied) {
            for (; word && progress; word &= word - 1)
                progress =
                    move_private(candidate.base + (offset + __builtin_ctzll(word)) * page_size);
            offset += 64;
        }
        success = memory::pages.reopen(candidate);
        if (success)
            memory::record(memory::Counter::folio_compacted);
    }
    __atomic_clear(&compacting, __ATOMIC_RELEASE);
    return success;
}

bool retry_extent(bool advised) {
    const auto mode = tuning::get(tuning::thp_defrag);
    // Mode 4 is an explicit throughput experiment. The default never
    // pays for migration on a fault, even when the mapping is advised.
    if ((mode == 4 || (advised && (mode & 2))) && compact())
        return true;
    if (mode & 1)
        __atomic_store_n(&compaction_requested, true, __ATOMIC_RELEASE);
    return false;
}

void defragment() {
    if (__atomic_exchange_n(&compaction_requested, false, __ATOMIC_ACQ_REL) &&
        (tuning::get(tuning::thp_defrag) & 1) && !memory::pages.free_spans())
        (void)compact();
}
