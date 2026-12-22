// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/compression.hpp>
#include <new>
#if __STDC_HOSTED__
#include <mutex>
#include <stdlib.h>
#else
#include <kernel/virtual_memory.hpp>
#include <kernel/debug.hpp>
#include <kernel/cpu.hpp>
#endif

namespace kernel::vm::compressed {
namespace {
#if __STDC_HOSTED__
using Lock = std::mutex;
using Guard = std::lock_guard<Lock>;

struct Allocation {
    void* base = nullptr;
    size_t count = 0;
};

[[noreturn]] void fail(const char*) {
    abort();
}
#else
using Lock = SpinLock;
using Guard = LockedIrq;
using Allocation = memory::PageAllocation;

[[noreturn]] void fail(const char* reason) {
    debug::panic("compressed-store", reason);
}
#endif

constexpr unsigned shard_count = 8, class_count = 15;
constexpr unsigned sizes[class_count] = {128,  192,  256,  384,  512,  768,  1024, 1280,
                                         1536, 1792, 2048, 2304, 2560, 3072, 3584};
struct Segment;
}

/** Stable handle, allocated from pool-owned metadata pages. The shard fixes its
 * synchronization identity; compaction may change segment/slot under that lock. */
struct Handle {
    Segment* segment = nullptr;
    uint64_t pattern = 0;
    unsigned references = 1;
    uint16_t bytes = 0, slot = 0;
    Codec codec = Codec::empty;
    uint8_t shard = 0;
};

static_assert(sizeof(Handle) == 32);

namespace {
struct Segment {
    Allocation allocation;
    Segment* previous = nullptr;
    Segment* next = nullptr;
    uint64_t occupied[4]{};
    uint16_t slots = 0, live = 0, offset = 0;
    uint8_t size_class = 0;

    Handle** owners() {
        return reinterpret_cast<Handle**>(this + 1);
    }

    uint8_t* data(unsigned slot) {
        return reinterpret_cast<uint8_t*>(this) + offset + slot * sizes[size_class];
    }
};

// Only nonfull slabs/segments are linked. Handle location itself identifies its
// slab, so a full slab needs no secondary allocation/index to be freed later.
constexpr unsigned slab_slots = 126;

struct Slab {
    Slab* previous = nullptr;
    Slab* next = nullptr;
    uint64_t occupied[2]{};
    unsigned live = 0;
    alignas(64) Handle handles[slab_slots];
};

static_assert(sizeof(Slab) == page_bytes && offsetof(Slab, handles) == 64);

struct alignas(64) Shard {
    Lock lock;
    Slab* slabs = nullptr;
    Segment* available[class_count]{};
};

Shard shards[shard_count];
uint64_t maximum = 0, charged = 0, metadata = 0, encoded = 0, entries = 0, repeated = 0;
uint64_t capacity_rejections = 0, savings_rejections = 0, allocation_failures = 0, moves = 0;
#if __STDC_HOSTED__ || TUNIX_SELF_TESTS
size_t allocation_budget = SIZE_MAX;
#endif

void add(uint64_t& counter, uint64_t value = 1) {
    __atomic_add_fetch(&counter, value, __ATOMIC_RELAXED);
}

void subtract(uint64_t& counter, uint64_t value) {
    __atomic_sub_fetch(&counter, value, __ATOMIC_RELAXED);
}

uint64_t read(const uint64_t& counter) {
    return __atomic_load_n(&counter, __ATOMIC_RELAXED);
}

bool reserve(size_t bytes) {
    auto previous = read(charged);
    for (;;) {
        const auto cap = read(maximum);
        if (previous > cap || bytes > cap - previous) {
            add(capacity_rejections);
            return false;
        }
        if (__atomic_compare_exchange_n(&charged, &previous, previous + bytes, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            return true;
    }
}

Allocation allocate(unsigned pages) {
    if (!reserve(size_t(pages) * page_bytes))
        return {};
    bool admitted = true;
#if __STDC_HOSTED__ || TUNIX_SELF_TESTS
    auto budget = __atomic_load_n(&allocation_budget, __ATOMIC_RELAXED);
    while (budget != SIZE_MAX) {
        if (!budget) {
            admitted = false;
            break;
        }
        if (__atomic_compare_exchange_n(&allocation_budget, &budget, budget - 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            break;
    }
#endif
    Allocation allocation;
    if (admitted) {
#if __STDC_HOSTED__
        allocation = {aligned_alloc(page_bytes, size_t(pages) * page_bytes), pages};
        if (allocation.base)
            __builtin_memset(allocation.base, 0, size_t(pages) * page_bytes);
#else
        allocation = memory::allocate_pages(pages); // Scattered order-zero physical frames.
#endif
    }
    if (!allocation.base) {
        subtract(charged, size_t(pages) * page_bytes);
        add(allocation_failures);
    }
    return allocation;
}

void free_allocation(Allocation allocation) {
    if (!allocation.base)
        return;
#if __STDC_HOSTED__
    free(allocation.base);
#else
    if (!memory::free_pages(allocation))
        fail("lost owned pool extent");
#endif
    subtract(charged, allocation.count * page_bytes);
}

template <class Node> void link(Node*& head, Node& node) {
    node.next = head;
    node.previous = nullptr;
    if (head)
        head->previous = &node;
    head = &node;
}

template <class Node> void unlink(Node*& head, Node& node) {
    if (node.previous)
        node.previous->next = node.next;
    else
        head = node.next;
    if (node.next)
        node.next->previous = node.previous;
    node.previous = node.next = nullptr;
}

unsigned free_slot(const uint64_t* mask, unsigned slots) {
    for (unsigned word = 0; word * 64 < slots; ++word) {
        const auto free = ~mask[word];
        if (free) {
            const auto slot = word * 64 + unsigned(__builtin_ctzll(free));
            if (slot < slots)
                return slot;
        }
    }
    return slots;
}

void mark(uint64_t* mask, unsigned slot, bool live) {
    if (live)
        mask[slot / 64] |= uint64_t(1) << (slot % 64);
    else
        mask[slot / 64] &= ~(uint64_t(1) << (slot % 64));
}

unsigned preferred_shard() {
#if __STDC_HOSTED__
    static unsigned sequence;
    return __atomic_fetch_add(&sequence, 1u, __ATOMIC_RELAXED) % shard_count;
#else
    // A locality hint, not affinity/authority. The chosen shard stays in Handle
    // even if this thread migrates before taking its lock.
    return x86::current_cpu().id.value % shard_count;
#endif
}

Handle* new_handle(unsigned index) {
    auto& shard = shards[index];
    Slab* prepared = nullptr;
    for (;;) {
        Handle* result = nullptr;
        {
            Guard guard(shard.lock);
            if (!shard.slabs && prepared) {
                link(shard.slabs, *prepared);
                prepared = nullptr;
            }
            if (auto* slab = shard.slabs) {
                const auto slot = free_slot(slab->occupied, slab_slots);
                if (slot == slab_slots)
                    fail("full slab on available list");
                mark(slab->occupied, slot, true);
                result = new (&slab->handles[slot]) Handle;
                result->shard = uint8_t(index);
                if (++slab->live == slab_slots)
                    unlink(shard.slabs, *slab);
            }
        }
        if (result) {
            if (prepared) {
                subtract(metadata, page_bytes);
                free_allocation({prepared, 1});
            }
            return result;
        }
        const auto allocation = allocate(1);
        if (!allocation.base)
            return nullptr;
        prepared = new (allocation.base) Slab;
        add(metadata, page_bytes);
    }
}

size_t segment_metadata(const Segment& segment) {
    return segment.offset;
}

Segment* new_segment(unsigned size_class) {
    unsigned selected_pages = 0, selected_slots = 0, selected_offset = 0;
    for (unsigned pages = 1; pages <= 8; ++pages) {
        unsigned slots = unsigned((pages * page_bytes - sizeof(Segment)) /
                                  (sizes[size_class] + sizeof(Handle*)));
        if (slots > 256)
            slots = 256;
        auto offset = unsigned((sizeof(Segment) + slots * sizeof(Handle*) + 15) & ~size_t(15));
        while (slots && offset + slots * sizes[size_class] > pages * page_bytes) {
            --slots;
            offset = unsigned((sizeof(Segment) + slots * sizeof(Handle*) + 15) & ~size_t(15));
        }
        if (slots && (!selected_pages || slots * selected_pages > selected_slots * pages)) {
            selected_pages = pages;
            selected_slots = slots;
            selected_offset = offset;
        }
    }
    const auto allocation = allocate(selected_pages);
    if (!allocation.base)
        return nullptr;
    auto* segment = new (allocation.base) Segment;
    segment->allocation = allocation;
    segment->slots = uint16_t(selected_slots);
    segment->offset = uint16_t(selected_offset);
    segment->size_class = uint8_t(size_class);
    add(metadata, segment_metadata(*segment));
    return segment;
}

void free_segment(Segment* segment) {
    if (!segment)
        return;
    const auto allocation = segment->allocation;
    subtract(metadata, segment_metadata(*segment));
    free_allocation(allocation);
}
}

void configure(uint64_t cap) {
    __atomic_store_n(&maximum, cap, __ATOMIC_RELEASE);
}

uint64_t limit() {
    return read(maximum);
}

Stats stats() {
    return {read(charged),
            read(metadata),
            read(encoded),
            read(entries),
            read(repeated),
            read(capacity_rejections),
            read(savings_rejections),
            read(allocation_failures),
            read(moves)};
}

Handle* detail::store(Codec codec, const void* input, size_t bytes, size_t min_saving,
                      Failure* failure) {
    unsigned size_class = 0;
    if (codec != Codec::repeated_word) {
        while (size_class < class_count && sizes[size_class] < bytes)
            ++size_class;
        if (codec != Codec::lz4 || !input || !bytes || min_saving >= page_bytes ||
            size_class == class_count || sizes[size_class] > page_bytes - min_saving) {
            if (failure)
                *failure = Failure::savings;
            add(savings_rejections);
            return nullptr;
        }
    } else if (!input || bytes != sizeof(uint64_t))
        return nullptr;
    const auto index = preferred_shard();
    auto* handle = new_handle(index);
    if (!handle)
        return nullptr;
    if (codec == Codec::repeated_word) {
        __builtin_memcpy(&handle->pattern, input, bytes);
        handle->codec = codec;
        add(entries);
        add(repeated);
        if (failure)
            *failure = Failure::none;
        return handle;
    }
    auto& shard = shards[index];
    Segment* prepared = nullptr;
    for (;;) {
        bool done = false;
        {
            Guard guard(shard.lock);
            if (!shard.available[size_class] && prepared) {
                link(shard.available[size_class], *prepared);
                prepared = nullptr;
            }
            if (auto* segment = shard.available[size_class]) {
                const auto slot = free_slot(segment->occupied, segment->slots);
                if (slot == segment->slots)
                    fail("full segment on available list");
                mark(segment->occupied, slot, true);
                segment->owners()[slot] = handle;
                __builtin_memcpy(segment->data(slot), input, bytes);
                handle->segment = segment;
                handle->slot = uint16_t(slot);
                handle->bytes = uint16_t(bytes);
                handle->codec = codec;
                if (++segment->live == segment->slots)
                    unlink(shard.available[size_class], *segment);
                done = true;
            }
        }
        if (done) {
            free_segment(prepared);
            add(entries);
            add(encoded, bytes);
            if (failure)
                *failure = Failure::none;
            return handle;
        }
        prepared = new_segment(size_class);
        if (!prepared) {
            release(handle); // Unpublished empty handle, no logical-entry charge.
            return nullptr;
        }
    }
}

bool detail::snapshot(const Handle& handle, void* output, size_t capacity, Codec& codec,
                      size_t& bytes) {
    if (!output || !__atomic_load_n(&handle.references, __ATOMIC_RELAXED))
        return false;
    Guard guard(shards[handle.shard].lock);
    codec = handle.codec;
    bytes = codec == Codec::repeated_word ? sizeof(uint64_t) : handle.bytes;
    if (!bytes || bytes > capacity)
        return false;
    if (codec == Codec::repeated_word)
        __builtin_memcpy(output, &handle.pattern, bytes);
    else if (codec == Codec::lz4 && handle.segment)
        __builtin_memcpy(output, handle.segment->data(handle.slot), bytes);
    else
        return false;
    return true;
}

size_t footprint(const Handle& handle) {
    if (handle.codec == Codec::repeated_word)
        return sizeof(Handle);
    for (auto bytes : sizes)
        if (handle.bytes <= bytes)
            return sizeof(Handle) + bytes;
    fail("invalid encoded size");
}

void retain(Handle* handle) {
    if (!handle)
        return;
    const auto previous = __atomic_fetch_add(&handle->references, 1u, __ATOMIC_RELAXED);
    if (!previous || previous == UINT32_MAX)
        fail("invalid handle reference");
}

void release(Handle* handle) {
    if (!handle || __atomic_sub_fetch(&handle->references, 1u, __ATOMIC_ACQ_REL))
        return;
    auto& shard = shards[handle->shard];
    Segment* retired_segment = nullptr;
    Slab* retired_slab = nullptr;
    {
        Guard guard(shard.lock);
        if (handle->codec != Codec::empty) {
            subtract(entries, 1);
            if (handle->codec == Codec::repeated_word)
                subtract(repeated, 1);
            else
                subtract(encoded, handle->bytes);
        }
        if (auto* segment = handle->segment) {
            if (segment->live == segment->slots)
                link(shard.available[segment->size_class], *segment);
            segment->owners()[handle->slot] = nullptr;
            mark(segment->occupied, handle->slot, false);
            if (!--segment->live) {
                unlink(shard.available[segment->size_class], *segment);
                retired_segment = segment;
            }
        }
        auto* slab = reinterpret_cast<Slab*>(uintptr_t(handle) & ~uintptr_t(page_bytes - 1));
        const auto slot = unsigned(handle - slab->handles);
        if (slab->live == slab_slots)
            link(shard.slabs, *slab);
        mark(slab->occupied, slot, false);
        if (!--slab->live) {
            unlink(shard.slabs, *slab);
            retired_slab = slab;
        }
    }
    free_segment(retired_segment);
    if (retired_slab) {
        subtract(metadata, page_bytes);
        free_allocation({retired_slab, 1});
    }
}

unsigned compact(unsigned maximum_objects) {
    unsigned completed = 0;
    for (unsigned index = 0; index < shard_count && completed < maximum_objects; ++index)
        for (unsigned cls = 0; cls < class_count && completed < maximum_objects; ++cls) {
            auto& shard = shards[index];
            for (;;) {
                Segment* retired = nullptr;
                bool moved = false;
                {
                    Guard guard(shard.lock);
                    Segment* sparse = nullptr;
                    Segment* dense = nullptr;
                    unsigned scanned = 0;
                    for (auto* s = shard.available[cls]; s && scanned++ < 32; s = s->next) {
                        if (!sparse || s->live < sparse->live)
                            sparse = s;
                        if (!dense || s->live >= dense->live)
                            dense = s;
                    }
                    if (sparse && dense && sparse != dense && completed < maximum_objects) {
                        unsigned source = 0;
                        while (source < sparse->slots && !sparse->owners()[source])
                            ++source;
                        const auto destination = free_slot(dense->occupied, dense->slots);
                        auto* handle = sparse->owners()[source];
                        __builtin_memcpy(dense->data(destination), sparse->data(source),
                                         handle->bytes);
                        dense->owners()[destination] = handle;
                        mark(dense->occupied, destination, true);
                        if (++dense->live == dense->slots)
                            unlink(shard.available[cls], *dense);
                        sparse->owners()[source] = nullptr;
                        mark(sparse->occupied, source, false);
                        handle->segment = dense;
                        handle->slot = uint16_t(destination);
                        if (!--sparse->live) {
                            unlink(shard.available[cls], *sparse);
                            retired = sparse;
                        }
                        moved = true;
                    }
                }
                free_segment(retired);
                if (!moved)
                    break;
                ++completed;
                add(moves);
                if (completed == maximum_objects)
                    break;
            }
        }
    return completed;
}

#if __STDC_HOSTED__ || TUNIX_SELF_TESTS
void test_allocations(size_t budget) {
    __atomic_store_n(&allocation_budget, budget, __ATOMIC_RELAXED);
}
#endif
}
