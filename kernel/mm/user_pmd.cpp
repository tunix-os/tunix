// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/user_pmd.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/memory.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/smp.hpp>
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <new>

namespace kernel::user::pmd {
namespace {
constexpr uint64_t present = 1, writable = 2, user = 4;
constexpr uint64_t accessed = 1ull << 5, dirty = 1ull << 6;
constexpr uint64_t address_mask = 0x000ffffffffff000ull;
constexpr uint64_t cow = 1ull << 9;
constexpr uint64_t allowed = cow | address_mask | present | writable | user | accessed | dirty |
                             (15ull << 59) | (1ull << 63);

uint64_t* table(uint64_t value) {
    return reinterpret_cast<uint64_t*>(memory::direct_base + (value & address_mask));
}

uint64_t* directory(const Space& space, uintptr_t address) {
    auto* level = table(space.root);
    for (unsigned shift = 39; shift > 21; shift -= 9) {
        const auto entry = __atomic_load_n(&level[(address >> shift) & 511], __ATOMIC_ACQUIRE);
        if (!(entry & present) || (entry & large))
            return nullptr;
        level = table(entry);
    }
    return &level[(address >> 21) & 511];
}

// Present 4 KiB entries and a present PMD always describe identical bytes
// and permissions during the switch. Walkers that observed the old size
// finish before a caller can modify any individual mapping.
void restore(Space& space, ObjectNode& node) {
    auto* slot = directory(space, node.key);
    if (!slot || !(*slot & large))
        debug::panic("user-pmd", "detached directory");
    auto* leaves = static_cast<uint64_t*>(node.object);
    // There is no subpage provenance for hardware A/D bits. Conservatively
    // age every constituent and assume dirty for a writable huge alias.
    const auto bits = accessed | ((*slot & writable) ? dirty : 0);
    for (size_t i = 0; i < bytes / memory::page_size; ++i)
        __atomic_store_n(leaves + i, leaves[i] | bits, __ATOMIC_RELAXED);
    const auto physical = reinterpret_cast<uintptr_t>(leaves) - memory::direct_base;
    __atomic_store_n(slot, physical | present | user | writable, __ATOMIC_RELEASE);
    if (!space.huge.remove(node))
        debug::panic("user-pmd", "lost deposit");
    memory::deallocate(&node);
}
}

uint64_t translation(uint64_t root, uintptr_t address) {
    // Nonfaulting futex readers cannot take VM locks or consult the deposit
    // index. A withdrawn table/frame lives through the TLB acknowledgement.
    for (unsigned shift = 39;; shift -= 9) {
        const auto* entries = table(root);
        const auto value = __atomic_load_n(&entries[(address >> shift) & 511], __ATOMIC_ACQUIRE);
        if (shift == 12)
            return value; // Also preserve nonpresent compressed tokens for fault dispatch.
        if (!(value & present))
            return 0;
        if (value & large) {
            if (shift != 21 && shift != 30)
                return 0;
            const auto offset = (1ull << shift) - 1;
            return (value & ~(offset & address_mask) & ~large) | (address & offset & address_mask);
        }
        root = value;
    }
}

uint64_t* deposit(const Space& space, uintptr_t address) {
    auto* node = space.huge.find(address & ~mask);
    if (!node)
        debug::panic("user-pmd", "missing leaf table");
    return static_cast<uint64_t*>(node->object);
}

void write_protect_fork(Space& space, uintptr_t base) {
    auto* slot = directory(space, base);
    if (!slot || !(*slot & large))
        debug::panic("user-pmd", "fork without PMD");
    if (!(*slot & writable))
        return;
    auto* leaves = deposit(space, base);
    for (size_t i = 0; i < bytes / memory::page_size; ++i)
        __atomic_store_n(leaves + i, (leaves[i] & ~(writable | dirty)) | cow, __ATOMIC_RELAXED);
    __atomic_store_n(slot, (*slot & ~(writable | dirty)) | cow, __ATOMIC_RELEASE);
}

bool promote(Space& space, uintptr_t base, bool unpublished) {
    if (base & mask || base < bottom || base > top - bytes)
        return false;
    auto* slot = directory(space, base);
    if (!slot || (*slot & (present | large)) != present)
        return false;
    auto* leaves = table(*slot);
    const auto first = __atomic_load_n(leaves, __ATOMIC_ACQUIRE) & ~(accessed | dirty);
    if ((first & (present | user)) != (present | user) || (first & (address_mask & mask)) ||
        (first & ~allowed))
        return false;
    for (size_t i = 0; i < bytes / memory::page_size; ++i) {
        const auto value = __atomic_load_n(&leaves[i], __ATOMIC_ACQUIRE);
        if ((value & ~(accessed | dirty)) != first + i * memory::page_size ||
            ((value & dirty) && !(value & writable)))
            return false;
    }
    auto* storage = memory::allocate(sizeof(ObjectNode), alignof(ObjectNode));
    if (!storage)
        return false;
    auto& node = *new (storage) ObjectNode;
    if (!space.huge.insert(node, base, leaves))
        debug::panic("user-pmd", "duplicate deposit");
    __atomic_store_n(slot, first | large | accessed, __ATOMIC_RELEASE);
    // Invalidate every former small translation. One INVLPG only covers
    // an entire span in the opposite (large -> small) direction.
    if (!unpublished)
        smp::shootdown(nullptr, 0, true, &space.active_cpus);
    memory::record(memory::Counter::pmd_promotions);
    return true;
}

void split(Space& space, uintptr_t begin, uintptr_t end) {
    if (begin >= end || !space.huge.count())
        return;
    uintptr_t last = 0;
    size_t count = 0;
    while (auto* node = space.huge.lower_bound(begin & ~mask)) {
        if (node->key >= end)
            break;
        last = node->key;
        restore(space, *node);
        ++count;
        begin = last + bytes;
    }
    if (count) {
        if (count == 1)
            smp::shootdown(&last, 1, false, &space.active_cpus);
        else
            smp::shootdown(nullptr, 0, true, &space.active_cpus);
        memory::record(memory::Counter::pmd_splits, count);
    }
}

void retire(Space& space) {
    while (auto* node = space.huge.lower_bound(0))
        restore(space, *node);
}
}
