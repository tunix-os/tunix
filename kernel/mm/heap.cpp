#include <kernel/heap.hpp>
#include <kernel/virtual_memory.hpp>
#if !__STDC_HOSTED__
#include <kernel/cpu.hpp>
#include <kernel/memory_lock.hpp>
#include <kernel/irq_state.hpp>
#endif

namespace kernel::memory {
namespace {
#if !__STDC_HOSTED__
SpinLock heap_lock;
#endif
bool writable_context() {
#if !__STDC_HOSTED__
    return allocation_context();
#else
    return true; // Host tests provide single-threaded page-allocation stubs.
#endif
}
struct Slab {
    Slab* previous;
    Slab* next;
    size_t slot_size, start, capacity, used;
    uint64_t bitmap[4];
};
struct Large {
    Large* previous;
    Large* next;
    PageAllocation allocation;
    void* pointer;
};
Slab* slabs[8]; // 16..2048 bytes; metadata lives in each slab's own page.
Large* large_allocations;
size_t rounded(size_t value, size_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }
}
void* allocate(size_t bytes, size_t alignment) {
    if (!writable_context() || !bytes || !alignment || (alignment & (alignment - 1)) || alignment > page_size) return nullptr;
    #if !__STDC_HOSTED__
    MutationGuard guard(heap_lock);
    #endif
    size_t index = 0, slot = 16;
    while (index < 8 && (slot < bytes || slot < alignment)) { slot *= 2; ++index; }
    if (index < 8) {
        auto* slab = slabs[index];
        while (slab && slab->used == slab->capacity) slab = slab->next;
        if (!slab) {
            const auto allocation = allocate_pages(1);
            if (!allocation.base) return nullptr;
            slab = static_cast<Slab*>(allocation.base);
            slab->slot_size = slot;
            slab->start = rounded(sizeof(Slab), slot);
            slab->capacity = (page_size - slab->start) / slot;
            slab->next = slabs[index];
            if (slab->next) slab->next->previous = slab;
            slabs[index] = slab;
        }
        for (size_t i = 0; i < slab->capacity; ++i) {
            const auto mask = 1ull << (i % 64);
            if (slab->bitmap[i / 64] & mask) continue;
            slab->bitmap[i / 64] |= mask;
            ++slab->used;
            return reinterpret_cast<uint8_t*>(slab) + slab->start + i * slot;
        }
        return nullptr;
    }
    const auto prefix = rounded(sizeof(Large), alignment);
    if (bytes > SIZE_MAX - prefix - (page_size - 1)) return nullptr;
    const auto count = (prefix + bytes + page_size - 1) / page_size;
    auto allocation = allocate_pages(count);
    if (!allocation.base) return nullptr;
    auto* large = static_cast<Large*>(allocation.base);
    large->allocation = allocation;
    large->pointer = reinterpret_cast<uint8_t*>(large) + prefix;
    large->next = large_allocations;
    if (large->next) large->next->previous = large;
    large_allocations = large;
    return large->pointer;
}
void* allocate_zeroed(size_t count, size_t bytes, size_t alignment) {
    if (!count || !bytes || bytes > SIZE_MAX / count) return nullptr;
    auto* result = static_cast<volatile uint8_t*>(allocate(count * bytes, alignment));
    if (result) for (size_t i = 0; i < count * bytes; ++i) result[i] = 0;
    return const_cast<uint8_t*>(result);
}
bool deallocate(void* pointer) {
    if (!pointer) return true;
    if (!writable_context()) return false;
    #if !__STDC_HOSTED__
    MutationGuard guard(heap_lock);
    #endif
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    // Traverse owned metadata rather than dereferencing an arbitrary pointer.
    for (size_t index = 0; index < 8; ++index) {
        for (auto* slab = slabs[index]; slab; slab = slab->next) {
            const auto start = reinterpret_cast<uintptr_t>(slab) + slab->start;
            if (address < start || address >= start + slab->capacity * slab->slot_size) continue;
            const auto offset = address - start;
            if (offset % slab->slot_size) return false;
            const auto slot = offset / slab->slot_size;
            const uint64_t mask = 1ull << (slot % 64);
            if (!(slab->bitmap[slot / 64] & mask)) return false;
            slab->bitmap[slot / 64] &= ~mask;
            if (--slab->used == 0) {
                if (slab->previous) slab->previous->next = slab->next;
                else slabs[index] = slab->next;
                if (slab->next) slab->next->previous = slab->previous;
                return free_pages({slab, 1, false});
            }
            return true;
        }
    }
    for (auto* large = large_allocations; large; large = large->next) {
        if (pointer != large->pointer) continue;
        const auto allocation = large->allocation;
        if (large->previous) large->previous->next = large->next;
        else large_allocations = large->next;
        if (large->next) large->next->previous = large->previous;
        return free_pages(allocation);
    }
    return false;
}
}
