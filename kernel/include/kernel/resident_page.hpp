#pragma once
#include <kernel/owned_pages.hpp>
#include <kernel/spinlock.hpp>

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
    uint64_t physical = 0; ///< PFN address. Stable while pinned or isolated.
    unsigned references;   ///< Atomic logical PTE/object/Ref/Pin ownership, not RSS.
    unsigned vm_pins = 0;  ///< Residency leases, independent of cache index pins.
    SpinLock lock;         ///< Never acquire VM topology or allocate while held.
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
