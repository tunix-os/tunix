// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::cache {
struct MappedSpace;
}

namespace kernel::user {
struct Backing;
struct Space;
struct SharedObject;
struct SharedSpace;
enum class RegionKind : uint8_t {
    ordinary,
    shadow_stack,
    device,
    service,
    user_helper,
    kernel_page,
    stack_guard
};
enum class HugePolicy : uint8_t { automatic, encourage, exclude };
enum class MemoryLock : uint8_t { unlocked, preparing, locked };
/// A fork copy of an unfinished draft stays private RW/NX, with no publication right.
enum class CodeState : uint8_t { none, reserved, draft, inherited, sealed };

/**
 * Intrusive half-open ranges. RegionIndex owns neither nodes nor backing.
 * Callers serialize mutations and keep nodes alive for readers. Address fields
 * may only change while a node is detached; permissions do not affect ordering.
 *
 * Nonowning address-range record; the address-space owner manages backing pins.
 * Use half-open [begin,end) bounds. Tree links and cached subtree summaries are
 * maintained by RegionIndex, not edited by callers while indexed.
 * @see [Subsystem contract](task-scalability-plan.md)
 */
struct Region {
    uintptr_t begin = 0, end = 0; ///< Half-open user virtual address range.
    uint64_t offset = 0;          ///< Byte offset into the associated backing object.
    unsigned permissions = 0;
    Backing* backing = nullptr; ///< Lifetime is managed by the enclosing address space.
    uint8_t protection_key = 0; // Address-space key; PKRU permissions are per thread.
    RegionKind kind = RegionKind::ordinary;
    MemoryLock memory_lock =
        MemoryLock::unlocked; ///< VM residency policy, never inherited by fork.
    bool omit_fork = false;   ///< Child inherits a hole.
    bool wipe_fork = false;   ///< Child inherits the reservation with fresh zero backing.
    uint8_t pattern = 0;      ///< TU_MADV_NORMAL, RANDOM or SEQUENTIAL.
    HugePolicy huge = HugePolicy::automatic; ///< madvise range policy, inherited on fork.
    CodeState code = CodeState::none; ///< Sealed regions can only be retired, never reopened.
    bool lock_publication = false; ///< Protect a new extent until future-lock admission finishes.
    unsigned height = 1;           ///< AVL balance metadata. Updated by RegionIndex.
    Region* left = nullptr;
    Region* right = nullptr;
    uintptr_t first = 0, last = 0;
    // VM-owned reverse-map membership; RegionIndex never follows these links.
    // Metadata admission reserves capacity before a topology transaction commits.
    SharedSpace* shared_mapping = nullptr; ///< Counted shared-object/space membership.
    Space* mapping_space = nullptr;
    Region* mapping_previous = nullptr;
    Region* mapping_next = nullptr;
    cache::MappedSpace* cache_mapping = nullptr; ///< Counted cache/space membership.
    size_t gap = 0;                              ///< Largest internal free span, in bytes.
    size_t pmd_gap = 0; ///< Largest internal span starting on a 2 MiB boundary, in bytes.
};

/**
 * AVL ordering bounds lookup depth even for adversarial mmap layouts. Subtree
 * gaps permit allocation searches to skip densely populated address ranges.
 *
 * Allocation-free region lookup and gap search over caller-owned nodes.
 * Use under the address-space topology lease. Returned pointers are borrowed;
 * removal detaches a record but does not release its backing or memory.
 * @see [Subsystem contract](task-scalability-plan.md)
 */
class RegionIndex {
public:
    RegionIndex() = default;
    RegionIndex(const RegionIndex&) = delete;
    RegionIndex& operator=(const RegionIndex&) = delete;
    Region* find(uintptr_t address) const;
    Region* lower_bound(uintptr_t address) const;
    Region* first_overlap(uintptr_t begin, uintptr_t end) const;
    bool covered(uintptr_t begin, uintptr_t end) const;
    bool insert(Region& region);
    Region* remove(uintptr_t begin);
    /// First free interval inside [begin, end), or zero on failure. The
    /// optional visit count measures nodes examined by this query alone.
    uintptr_t find_gap(uintptr_t begin, uintptr_t end, size_t bytes,
                       size_t* visited = nullptr) const;
    /// As find_gap, with a power-of-two alignment in bytes. Ordinary
    /// and PMD-aligned requests skip subtrees using cached free spans.
    uintptr_t find_aligned_gap(uintptr_t begin, uintptr_t end, size_t bytes, size_t alignment,
                               size_t* visited = nullptr) const;

    size_t bytes() const {
        return bytes_;
    }

    size_t count() const {
        return count_;
    }

    const Region* root() const {
        return root_;
    }

private:
    Region* root_ = nullptr;
    size_t count_ = 0, bytes_ = 0;
};
}
