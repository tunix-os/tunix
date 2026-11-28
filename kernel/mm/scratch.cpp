#include <kernel/scratch.hpp>
#include <kernel/boot_cpu_array.hpp>
#include <kernel/memory_lock.hpp>
#include <kernel/tuning.hpp>

namespace kernel::memory {
namespace {
constexpr unsigned slots_per_shard = 8;

struct Slot {
    PageAllocation pages;
    uint64_t generation = 0;
    bool busy = false; // Includes allocation outside the lock.
};

struct alignas(64) Shard {
    SpinLock lock;
    Slot slots[slots_per_shard];
    uint64_t hits = 0, misses = 0;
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

ScratchAllocation token(unsigned shard, unsigned index, const Slot& slot) {
    ScratchAllocation result(slot.pages);
    result.slot = size_t(shard) * slots_per_shard + index;
    result.generation = slot.generation;
    return result;
}
}

bool prepare_scratch_shards(size_t aps) { return shards.prepare(aps); }

ScratchAllocation acquire_scratch(size_t count) {
    if (!count || !allocation_context())
        return {};
    unsigned home;
    {
        x86::IrqGuard guard;
        home = x86::current_cpu().id.value;
    }
    const size_t shard_count = shards.size();
    unsigned vacant = slots_per_shard, victim = slots_per_shard;
    // First try the local shard. A migrated owner may reuse another CPU's idle
    // backing; locks are never nested, and a token remembers its original shard.
    for (size_t n = 0; n < shard_count; ++n) {
        const auto id = (size_t(home) + n) % shard_count;
        auto& shard = shards[id];
        LockedIrq guard(shard.lock);
        for (unsigned i = 0; i < slots_per_shard; ++i) {
            auto& slot = shard.slots[i];
            if (!slot.busy && slot.pages.base && slot.pages.count == count &&
                slot.generation != UINT64_MAX && tuning::get(tuning::scratch_pages)) {
                slot.busy = true;
                ++slot.generation;
                ++shard.hits;
                return token(id, i, slot);
            }
            if (!n && !slot.busy && !slot.pages.base && slot.generation != UINT64_MAX)
                vacant = i;
            if (!n && !slot.busy && slot.pages.base && slot.generation != UINT64_MAX)
                victim = i;
        }
    }
    auto& shard = shards[home];
    if (vacant == slots_per_shard)
        vacant = victim;
    PageAllocation displaced;
    bool pooled = false;
    {
        LockedIrq guard(shard.lock);
        ++shard.misses;
        if (vacant != slots_per_shard) {
            auto& slot = shard.slots[vacant];
            // Another borrower can win the vacancy between the two locks.
            if (!slot.busy && slot.generation != UINT64_MAX) {
                // A sequence of small requests must not permanently fill every
                // slot and force later bulk I/O back to mapping per syscall.
                displaced = slot.pages;
                slot.pages = {};
                if (displaced.base)
                    __atomic_sub_fetch(&retained, displaced.count, __ATOMIC_RELEASE);
                if (charge(count)) {
                    slot.busy = true;
                    ++slot.generation;
                    pooled = true;
                }
            }
        }
    }
    if (displaced.base)
        free_pages(displaced);
    auto pages = backing(count);
    if (!pages.base) {
        // Only idle backing participates; this operation never waits for an
        // active owner's memory or consumes a driver's prepaid progress reserve.
        trim_scratch();
        pages = backing(count);
    }
    if (!pooled)
        return ScratchAllocation(pages);
    LockedIrq guard(shard.lock);
    auto& slot = shard.slots[vacant];
    slot.pages = pages;
    if (!pages.base) {
        slot.busy = false;
        __atomic_sub_fetch(&retained, count, __ATOMIC_RELEASE);
        return {};
    }
    return token(home, vacant, slot);
}

bool release_scratch(ScratchAllocation& allocation) {
    if (!allocation_context())
        return false;
    if (!allocation.base)
        return true;
    PageAllocation retire;
    if (allocation.slot == SIZE_MAX) {
        retire = allocation;
    } else {
        if (allocation.slot / slots_per_shard >= shards.size())
            return false;
        auto& shard = shards[allocation.slot / slots_per_shard];
        LockedIrq guard(shard.lock);
        auto& slot = shard.slots[allocation.slot % slots_per_shard];
        if (!slot.busy || slot.pages.base != allocation.base ||
            slot.pages.count != allocation.count || slot.generation != allocation.generation)
            return false;
        slot.busy = false;
        if (__atomic_load_n(&retained, __ATOMIC_RELAXED) > tuning::get(tuning::scratch_pages)) {
            retire = slot.pages;
            slot.pages = {};
            __atomic_sub_fetch(&retained, retire.count, __ATOMIC_RELEASE);
        }
    }
    allocation = {};
    return !retire.base || free_pages(retire);
}

size_t trim_scratch() {
    if (!allocation_context())
        return 0;
    size_t reclaimed = 0;
    for (unsigned cpu = 0, online = smp::online_count(); cpu < online; ++cpu) {
        auto& shard = shards[cpu];
        for (auto& slot : shard.slots) {
            PageAllocation retire;
            {
                LockedIrq guard(shard.lock);
                if (!slot.busy && slot.pages.base) {
                    retire = slot.pages;
                    slot.pages = {};
                    __atomic_sub_fetch(&retained, retire.count, __ATOMIC_RELEASE);
                }
            }
            if (retire.base && free_pages(retire))
                reclaimed += retire.count;
        }
    }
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
