// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/scratch.hpp>
#include <kernel/boot_cpu_array.hpp>
#include <kernel/heap.hpp>
#include <new>
#include <kernel/memory_lock.hpp>
#include <kernel/tuning.hpp>

namespace kernel::memory {
namespace {
// Hashing bounds the common lookup cost, never the number of borrowers.
// The page budget pays for both active and idle extents. Each retained
// allocation owns one small record until pressure returns it to the VM.
struct Slot {
    PageAllocation pages;
    uint64_t generation;
    Slot* next;
    Slot** link;
    Slot* older;
    Slot* newer;

    void insert(Slot*& head) {
        next = head;
        link = &head;
        if (next)
            next->link = &next;
        head = this;
    }

    void unlink() {
        if (next)
            next->link = link;
        *link = next;
    }
};

struct alignas(64) Shard {
    SpinLock lock;
    static constexpr unsigned bins = 64;
    Slot* active[bins]{}; ///< Keyed by a never-reused borrower generation.
    Slot* idle[bins]{};   ///< Exact lengths, most recently used first.
    Slot* oldest = nullptr;
    Slot* newest = nullptr;
    size_t idle_count = 0;
    uint64_t serial = 0, hits = 0, misses = 0;

    // No stale token ever dereferences an address retained by its caller.
    // Only a matching active generation in this shard can return a mapping.
    ScratchAllocation lend(unsigned id, Slot& slot) {
        slot.generation = ++serial;
        slot.insert(active[serial % bins]);
        ScratchAllocation result(slot.pages);
        result.slot = id;
        result.generation = serial;
        return result;
    }

    void retain(Slot& slot) {
        slot.insert(idle[slot.pages.count % bins]);
        slot.older = newest;
        slot.newer = nullptr;
        if (newest)
            newest->newer = &slot;
        else
            oldest = &slot;
        newest = &slot;
        ++idle_count;
    }

    void detach(Slot& slot) {
        slot.unlink();
        if (slot.older)
            slot.older->newer = slot.newer;
        else
            oldest = slot.newer;
        if (slot.newer)
            slot.newer->older = slot.older;
        else
            newest = slot.older;
        --idle_count;
    }
};

BootCpuArray<Shard> shards;
uint64_t retained = 0; // Includes busy and preparing pooled backing.
#if TUNIX_SELF_TESTS
bool deny_backing = false;
#endif

PageAllocation backing(size_t count) {
#if TUNIX_SELF_TESTS
    if (__atomic_load_n(&deny_backing, __ATOMIC_RELAXED))
        return {};
#endif
    return allocate_pages(count);
}

bool charge(size_t count) {
    const auto limit = tuning::get(tuning::scratch_pages);
    auto used = __atomic_load_n(&retained, __ATOMIC_RELAXED);
    while (count <= limit && used <= limit - count) {
        if (__atomic_compare_exchange_n(&retained, &used, used + count, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

bool discard(Slot& slot) {
    const auto pages = slot.pages;
    slot.~Slot();
    deallocate(&slot);
    __atomic_sub_fetch(&retained, pages.count, __ATOMIC_RELEASE);
    return free_pages(pages);
}

// One pass over the initial idle population. No lock spans an unmap and
// no amount of concurrent returning traffic can keep this pass running.
size_t trim(Shard& shard, size_t goal) {
    size_t remaining;
    {
        LockedIrq guard(shard.lock);
        remaining = shard.idle_count;
    }
    size_t released = 0;
    while (remaining-- && released < goal) {
        Slot* victim;
        {
            LockedIrq guard(shard.lock);
            victim = shard.oldest;
            if (!victim)
                break;
            shard.detach(*victim);
        }
        const auto count = victim->pages.count;
        if (discard(*victim))
            released += count;
    }
    return released;
}

bool reserve(size_t count, size_t limit, unsigned home) {
    if (count > limit)
        return false;
    if (charge(count))
        return true;
    // Rotate through idle backing only when the page budget is full.
    // An active owner (possibly DMA quarantine) can never be displaced.
    const auto n = shards.size();
    for (size_t i = 0; i < n; ++i) {
        const auto used = __atomic_load_n(&retained, __ATOMIC_RELAXED);
        const auto goal = used > limit - count ? used - (limit - count) : 0;
        if (goal)
            trim(shards[(home + i) % n], goal);
        if (charge(count))
            return true;
    }
    return false;
}
}

bool prepare_scratch_shards(size_t aps) {
    return shards.prepare(aps);
}

ScratchAllocation acquire_scratch(size_t count) {
    if (!count || !allocation_context())
        return {};
    unsigned home;
    {
        x86::IrqGuard guard;
        home = x86::current_cpu().id.value;
    }
    const auto limit = tuning::get(tuning::scratch_pages);
    const auto n = shards.size();
    // Prefer local buffers. Migrated threads can reuse remote mappings.
    // A shard lock covers list membership only, never backing allocation.
    if (count <= limit)
        for (size_t i = 0; i < n; ++i) {
            const auto id = (home + i) % n;
            auto& shard = shards[id];
            LockedIrq guard(shard.lock);
            if (shard.serial == UINT64_MAX)
                continue;
            for (auto* s = shard.idle[count % Shard::bins]; s; s = s->next) {
                if (s->pages.count != count)
                    continue;
                shard.detach(*s);
                ++shard.hits;
                return shard.lend(id, *s);
            }
        }

    const auto charged = reserve(count, limit, home);
    auto pages = backing(count);
    if (!pages.base) {
        trim_scratch();
        pages = backing(count);
    }
    auto* storage = charged && pages.base ? allocate(sizeof(Slot), alignof(Slot)) : nullptr;
    auto& shard = shards[home];
    {
        LockedIrq guard(shard.lock);
        ++shard.misses;
        if (storage && shard.serial != UINT64_MAX) {
            auto* slot = new (storage) Slot{};
            slot->pages = pages;
            return shard.lend(home, *slot);
        }
    }
    // No descriptor is required for the ordinary allocate/release path.
    if (charged)
        __atomic_sub_fetch(&retained, count, __ATOMIC_RELEASE);
    if (storage)
        deallocate(storage);
    return ScratchAllocation(pages);
}

bool release_scratch(ScratchAllocation& allocation) {
    if (!allocation_context())
        return false;
    if (!allocation.base)
        return true;
    if (allocation.slot == SIZE_MAX) {
        const auto pages = allocation;
        allocation = {};
        return free_pages(pages);
    }
    if (allocation.slot >= shards.size() || !allocation.generation)
        return false;
    auto& shard = shards[allocation.slot];
    Slot* slot;
    {
        LockedIrq guard(shard.lock);
        slot = shard.active[allocation.generation % Shard::bins];
        while (slot && slot->generation != allocation.generation)
            slot = slot->next;
        if (!slot || slot->pages.base != allocation.base || slot->pages.count != allocation.count)
            return false;
        slot->unlink();
        allocation = {};
        if (shard.serial != UINT64_MAX &&
            __atomic_load_n(&retained, __ATOMIC_RELAXED) <= tuning::get(tuning::scratch_pages)) {
            shard.retain(*slot);
            return true;
        }
    }
    return discard(*slot);
}

size_t trim_scratch() {
    if (!allocation_context())
        return 0;
    size_t reclaimed = 0;
    for (unsigned cpu = 0, online = smp::online_count(); cpu < online; ++cpu)
        reclaimed += trim(shards[cpu], SIZE_MAX);
    return reclaimed;
}

#if TUNIX_SELF_TESTS
void scratch_deny_backing(bool deny) {
    __atomic_store_n(&deny_backing, deny, __ATOMIC_RELAXED);
}
#endif

uint64_t scratch_metric(unsigned index) {
    if (index == 2)
        return __atomic_load_n(&retained, __ATOMIC_RELAXED);
    uint64_t total = 0;
    for (unsigned cpu = 0, online = smp::online_count(); cpu < online; ++cpu) {
        auto& shard = shards[cpu];
        LockedIrq guard(shard.lock);
        total += index ? shard.misses : shard.hits;
    }
    return total;
}
}
