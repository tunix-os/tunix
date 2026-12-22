// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/heap.hpp>
#include <kernel/object_index.hpp>
#include <kernel/virtual_memory.hpp>
#if !__STDC_HOSTED__
#include <kernel/frame_cache.hpp>
#include <kernel/boot_cpu_array.hpp>
#include <kernel/memory_lock.hpp>
#include <kernel/scratch.hpp>
#endif

namespace kernel::memory {
namespace {
#if !__STDC_HOSTED__
size_t pool_count() {
    return smp::online_count();
}

using Pin = MemoryPin;

bool writable_context() {
    return allocation_context();
}

size_t local_pool() {
    return x86::current_cpu().id.value;
}
#else
constexpr size_t pool_count() {
    return 1;
}

struct Pin {};

bool writable_context() {
    return true;
}

size_t local_pool() {
    return 0;
}
#endif

// The ownership index lives inside the allocation itself. A lookup may copy
// an owner ID, but must not retain this pointer after dropping protection.
struct Record {
    ObjectNode index_node;
    uintptr_t key;
    size_t owner, size_class; // Class eight denotes a dedicated large allocation.
};

// Small objects share one mapped page. Intrusive lists track all slabs and
// those with available slots; bitmap bits denote live object ownership.
struct Slab : Record {
    Slab* previous;
    Slab* next;
    Slab* available_previous;
    Slab* available_next;
    size_t slot_size, start, capacity, used;
    uint64_t bitmap[4];
};

// Large allocations have their own extent and a prefix holding metadata.
// Only the exact returned pointer is accepted by deallocate().
struct Large : Record {
    Large* previous;
    Large* next;
    PageAllocation allocation;
    void* pointer;
};

struct alignas(64) Pool {
#if !__STDC_HOSTED__
    SpinLock lock;
#endif
    Slab* slabs[8]{};
    Slab* available[8]{};
    Slab* empty[8]{}; // At most one retained empty page per size class and CPU.
    Large* large = nullptr;
};

#if !__STDC_HOSTED__
BootCpuArray<Pool> pools;
#else
Pool pools[1];
#endif

class Guard {
#if !__STDC_HOSTED__
    LockedIrq guard_;

public:
    explicit Guard(Pool& pool) : guard_(pool.lock) {}
#else
public:
    explicit Guard(Pool&) {}
#endif
};

// Shards bound contention; intrusive AVL indexes also bound lookup/removal
// when a large guest accumulates many allocations in each shard.
constexpr size_t bucket_count = 256;

struct alignas(64) Bucket {
#if !__STDC_HOSTED__
    SpinLock lock;
#endif
    ObjectIndex index;
};

Bucket buckets[bucket_count];

class IndexGuard {
#if !__STDC_HOSTED__
    LockedIrq guard_;

public:
    explicit IndexGuard(Bucket& bucket) : guard_(bucket.lock) {}
#else
public:
    explicit IndexGuard(Bucket&) {}
#endif
};

uintptr_t page_key(const void* pointer) {
    return reinterpret_cast<uintptr_t>(pointer) & ~(page_size - 1);
}

Bucket& bucket_for(uintptr_t key) {
    const auto page = key / page_size;
    return buckets[(page ^ (page >> 10) ^ (page >> 20)) % bucket_count];
}

// Lock order: owner pool -> index bucket. An initial lookup copies only the
// owner ID, drops the bucket lock, then revalidates under that pool's lock.
void index_add(Record& record, const void* pointer, size_t owner, size_t size_class) {
    record.key = page_key(pointer);
    record.owner = owner;
    record.size_class = size_class;
    auto& bucket = bucket_for(record.key);
    IndexGuard guard(bucket);
    (void)bucket.index.insert(record.index_node, record.key, &record);
}

void index_remove(Record& record) {
    auto& bucket = bucket_for(record.key);
    IndexGuard guard(bucket);
    (void)bucket.index.remove(record.index_node);
}

size_t index_owner(uintptr_t key) {
    auto& bucket = bucket_for(key);
    IndexGuard guard(bucket);
    const auto* node = bucket.index.find(key);
    return node ? static_cast<Record*>(node->object)->owner : SIZE_MAX;
}

Record* index_find(uintptr_t key, size_t owner) {
    auto& bucket = bucket_for(key);
    IndexGuard guard(bucket);
    const auto* node = bucket.index.find(key);
    auto* record = node ? static_cast<Record*>(node->object) : nullptr;
    return record && record->owner == owner ? record : nullptr;
}

size_t rounded(size_t value, size_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

void available_add(Pool& pool, size_t index, Slab& slab) {
    slab.available_previous = nullptr;
    slab.available_next = pool.available[index];
    if (slab.available_next)
        slab.available_next->available_previous = &slab;
    pool.available[index] = &slab;
}

void available_remove(Pool& pool, size_t index, Slab& slab) {
    if (slab.available_previous)
        slab.available_previous->available_next = slab.available_next;
    else
        pool.available[index] = slab.available_next;
    if (slab.available_next)
        slab.available_next->available_previous = slab.available_previous;
    slab.available_previous = slab.available_next = nullptr;
}

// Remove every published reference while holding the owner pool lock.
// Only after detachment may the backing page be unmapped and reclaimed.
void detach(Pool& pool, size_t index, Slab& slab) {
    index_remove(slab);
    if (slab.previous)
        slab.previous->next = slab.next;
    else
        pool.slabs[index] = slab.next;
    if (slab.next)
        slab.next->previous = slab.previous;
    available_remove(pool, index, slab);
    if (pool.empty[index] == &slab)
        pool.empty[index] = nullptr;
}

// Claim one free slot and update availability before exposing the object.
// A formerly empty retained slab now counts as actively owned.
void* take(Pool& pool, size_t index, Slab& slab) {
    for (size_t word = 0; word < 4; ++word) {
        const auto bits = ~slab.bitmap[word];
        if (!bits)
            continue;
        const auto bit = unsigned(__builtin_ctzll(bits));
        const auto slot = word * 64 + bit;
        if (slot >= slab.capacity)
            return nullptr;
        slab.bitmap[word] |= 1ull << bit;
        if (!slab.used && pool.empty[index] == &slab)
            pool.empty[index] = nullptr;
        if (++slab.used == slab.capacity)
            available_remove(pool, index, slab);
        return reinterpret_cast<uint8_t*>(&slab) + slab.start + slot * slab.slot_size;
    }
    return nullptr;
}

// A single heap page needs neither a guard nor a contiguous virtual extent.
// The permanent supervisor RAM mapping already has the desired WB/RW/NX
// permissions. Its translation is independent of the frame's heap lifetime.
PageAllocation heap_pages(size_t count) {
#if !__STDC_HOSTED__
    if (count == 1) {
        const auto frame = allocate_frame();
        if (!frame)
            return {};
        auto* base = reinterpret_cast<void*>(direct_base + frame);
        auto* cursor = base;
        size_t words = page_size / sizeof(uint64_t);
        asm volatile("rep stosq" : "+D"(cursor), "+c"(words) : "a"(uint64_t(0)) : "memory");
        return {base, 1, false};
    }
#endif
    return allocate_pages(count);
}

bool release_heap_pages(PageAllocation allocation) {
#if !__STDC_HOSTED__
    if (allocation.count == 1) {
        release_frame(reinterpret_cast<uintptr_t>(allocation.base) - direct_base);
        return true;
    }
#endif
    return free_pages(allocation);
}

// VM preparation runs without a heap lock. Trimming retained empty slabs
// provides one recovery attempt when the first backing allocation fails.
PageAllocation backing(size_t count) {
    auto result = heap_pages(count);
    if (!result.base) {
        trim_heap();
        result = heap_pages(count);
    }
    return result;
}
}

// Select a pool once, then separate the lock-protected fast path from VM
// preparation. A memory checkpoint may migrate the thread during preparation.
void* allocate(size_t bytes, size_t alignment) {
    if (!writable_context() || !bytes || !alignment || (alignment & (alignment - 1)) ||
        alignment > page_size)
        return nullptr;

    [[maybe_unused]] Pin pin; // Preserve the pool choice, never hold its lock across VM work.

    const auto owner = local_pool();
    auto& pool = pools[owner]; // May become a remote pool across backing preparation.
    size_t index = 0, slot = 16;
    while (index < 8 && (slot < bytes || slot < alignment)) {
        slot *= 2;
        ++index;
    }
    if (index < 8) {
        {
            Guard guard(pool);
            if (pool.available[index])
                return take(pool, index, *pool.available[index]);
        }
        const auto allocation = backing(1);
        if (!allocation.base)
            return nullptr;
        auto& slab = *static_cast<Slab*>(allocation.base);
        slab.slot_size = slot;
        slab.start = rounded(sizeof(Slab), slot);
        slab.capacity = (page_size - slab.start) / slot;
        Guard guard(pool);
        slab.next = pool.slabs[index];
        if (slab.next)
            slab.next->previous = &slab;
        pool.slabs[index] = &slab;
        available_add(pool, index, slab);
        index_add(slab, &slab, owner, index);
        return take(pool, index, slab);
    }

    const auto prefix = rounded(sizeof(Large), alignment);
    if (bytes > SIZE_MAX - prefix - (page_size - 1))
        return nullptr;
    const auto allocation = backing((prefix + bytes + page_size - 1) / page_size);
    if (!allocation.base)
        return nullptr;
    auto* large = static_cast<Large*>(allocation.base);
    large->allocation = allocation;
    large->pointer = reinterpret_cast<uint8_t*>(large) + prefix;
    Guard guard(pool);
    large->next = pool.large;
    if (large->next)
        large->next->previous = large;
    pool.large = large;
    index_add(*large, large->pointer, owner, 8);
    return large->pointer;
}

// Zero privately owned storage in bounded chunks, with scheduling points
// between chunks. REP operations preserve the production GPR-only policy.
void* allocate_zeroed(size_t count, size_t bytes, size_t alignment) {
    if (!count || !bytes || bytes > SIZE_MAX / count)
        return nullptr;
    auto* result = static_cast<uint8_t*>(allocate(count * bytes, alignment));
    if (!result)
        return nullptr;
    const auto total = count * bytes;
    for (size_t offset = 0; offset < total;) {
        const auto remaining = total - offset;
        const size_t length = remaining < 32 * page_size ? remaining : 32 * page_size;
        auto* destination = result + offset;
        size_t words = length / sizeof(uint64_t), tail = length % sizeof(uint64_t);
        // REP string operations use GPRs and avoid per-byte branch overhead.
        asm volatile("rep stosq" : "+D"(destination), "+c"(words) : "a"(uint64_t(0)) : "memory");
        asm volatile("rep stosb" : "+D"(destination), "+c"(tail) : "a"(uint8_t(0)) : "memory");
        offset += length;
#if !__STDC_HOSTED__
        if (offset < total)
            memory_checkpoint();
#endif
    }
    return result;
}

// Remote frees first identify the pool, then revalidate the index entry
// under that pool's lock. This avoids dereferencing reclaimed slab metadata.
bool deallocate(void* pointer) {
    if (!pointer)
        return true;
    if (!writable_context())
        return false;
    [[maybe_unused]] Pin pin;
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    const auto key = page_key(pointer);
    const auto owner = index_owner(key);
    if (owner == SIZE_MAX)
        return false;
    auto& pool = pools[owner];

    PageAllocation reclaim;
    {
        Guard guard(pool);
        auto* record = index_find(key, owner);
        if (!record)
            return false; // Detached or reassigned since the first lookup.
        if (record->size_class < 8) {
            auto* slab = static_cast<Slab*>(record);
            const auto index = slab->size_class;
            const auto start = reinterpret_cast<uintptr_t>(slab) + slab->start;
            if (address < start || address >= start + slab->capacity * slab->slot_size)
                return false;
            const auto offset = address - start;
            if (offset % slab->slot_size)
                return false;
            const auto slot = offset / slab->slot_size;
            const uint64_t mask = 1ull << (slot % 64);
            if (!(slab->bitmap[slot / 64] & mask))
                return false;
            slab->bitmap[slot / 64] &= ~mask;
            if (slab->used-- == slab->capacity)
                available_add(pool, index, *slab);
            if (!slab->used) {
                if (pool.empty[index]) {
                    detach(pool, index, *slab);
                    reclaim = {slab, 1, false};
                } else
                    pool.empty[index] = slab;
            }
        } else {
            auto* large = static_cast<Large*>(record);
            if (pointer != large->pointer)
                return false;
            reclaim = large->allocation;
            index_remove(*large);
            if (large->previous)
                large->previous->next = large->next;
            else
                pool.large = large->next;
            if (large->next)
                large->next->previous = large->previous;
        }
    }
    return !reclaim.base || release_heap_pages(reclaim);
}

#if !__STDC_HOSTED__
bool prepare_heap_pools(size_t aps) {
    return pools.prepare(aps);
}
#endif

// Retire idle operation scratch, then detach retained empty slabs under their
// pool locks. Free pages outside locks so VM work never nests beneath locking.
size_t trim_heap() {
    if (!writable_context())
        return 0;
    size_t reclaimed = 0;
#if !__STDC_HOSTED__
    reclaimed += trim_scratch();
#endif
    for (size_t cpu = 0, online = pool_count(); cpu < online; ++cpu) {
        auto& pool = pools[cpu];
        for (size_t index = 0; index < 8; ++index) {
            Slab* slab;
            {
                Guard guard(pool);
                slab = pool.empty[index];
                if (slab)
                    detach(pool, index, *slab);
            }
            if (slab && release_heap_pages({slab, 1, false}))
                ++reclaimed;
        }
    }
    return reclaimed;
}
}
