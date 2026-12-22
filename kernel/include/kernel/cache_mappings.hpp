// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/object_index.hpp>
#include <kernel/wait.hpp>

namespace kernel::user {
struct Region;
struct Space;
}

namespace kernel::cache {
struct Object;

/** One cache incarnation's membership in a VM address space. Regions retain the
 * record through splits/fork; topology ownership protects its per-space list.
 * The backing file/image retains Object lifetime. No allocation runs under lock.
 */
struct MappedSpace {
    ObjectNode index;                ///< Address-space identity in the object's ordered index.
    Object* object = nullptr;        ///< Retained by each region's file/image backing.
    user::Space* space = nullptr;    ///< Weak identity; reclaim must try-retain before use.
    user::Region* regions = nullptr; ///< Published list protected by space topology.
    size_t references = 0;           ///< Published plus transaction-reserved region memberships.
};

/** Common reverse-map admission for ordinary files and immutable image pages.
 * gate serializes revocation; lock protects the ordered address-space index,
 * region counts and fault-publication epoch. Never take VM topology while locked.
 * A revoker closes new-space/fault publication, then visits bounded space batches
 * without allocating scratch proportional to the number of processes.
 */
struct Mappings {
    SpinLock lock;           ///< Short index/admission operations; never acquire VM topology here.
    ObjectIndex spaces;      ///< One MappedSpace per participating address space.
    size_t regions = 0;      ///< Published and reserved region memberships.
    bool retiring = false;   ///< Closes new-space admission and cache fault publication.
    uint64_t generation = 0; ///< Invalidates fills prepared before revocation.
    thread::Mutex gate;      ///< Serializes sleepable revocation through cache invalidation.
    thread::WaitQueue changed; ///< New mappings/faults retry after retirement ends.

    /// Observational quota count; does not pin or stabilize membership.
    size_t count() const {
        return __atomic_load_n(&regions, __ATOMIC_ACQUIRE);
    }
};
}
