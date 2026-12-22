// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/owned_pages.hpp>
#include <kernel/workload_resources.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::user::owned {
struct Managed;
}

namespace kernel::cache {
struct Entry;
}

namespace kernel::user::workload {
/// Circular list only for applications requesting targeted reclaim. The
/// pager takes a page lease and drops this lock before entering VM topology.
struct ResidentSet {
    SpinLock lock;
    owned::Managed* head = nullptr;
    size_t anonymous_count = 0;
    size_t cache_count = 0;         ///< Like cached, protected by the cache index lock.
    cache::Entry* cached = nullptr; ///< Only under the file-cache index lock.
};
}

namespace kernel::user::owned {

/**
 * Shared head of an anonymous/shared VM page or a file-cache entry. The
 * address is stable while any reference exists. File entries already own
 * their physical frame and reverse maps, so mapping them needs neither
 * another descriptor nor a copy of the file data. Anonymous pages keep
 * additional alias and compression state in owned_pages.cpp.
 *
 * A cache entry starts with zero VM references. The first mapping lends
 * one cache pin to the PFN index. The final release removes the index entry
 * before returning that pin. A new mapping can then start a new loan.
 */
struct Page {
    uint64_t physical = 0;    ///< PFN address. Stable while pinned or isolated.
    unsigned references;      ///< Atomic logical PTE/object/Ref/Pin ownership, not RSS.
    unsigned locked_maps = 0; ///< mlock counts physical ownership only on 0 <-> 1.
    unsigned vm_pins = 0;     ///< Residency leases, independent of cache index pins.
    SpinLock lock;            ///< Never acquire VM topology or allocate while held.
    State phase = State::resident;
    Kind kind = Kind::unclassified;
    enum class Origin : uint8_t { cache, vm };
    const Origin origin;

    bool loan() const {
        return origin == Origin::cache;
    }

    bool shadow = false;

    /// Shard-local radix key. Used only by the physical cache-loan index.
    uint64_t index_key() const;

protected:
    constexpr explicit Page(Origin provider)
        : references(provider == Origin::cache ? 0 : 1), origin(provider) {}
};
}
