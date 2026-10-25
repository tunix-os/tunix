#pragma once
#include <kernel/device_resources.hpp>

namespace kernel::device {
// Firmware reservations and device ownership share this control-plane index.
// Owner zero denotes boot-long firmware use; nonzero owners are trusted device
// incarnations. Same-owner aliases may overlap. No release is exposed: unmapping
// an AML region does not establish that firmware relinquished the hardware.
class OwnershipLedger {
public:
    static constexpr size_t capacity = 1024;
    bool reserve(Space, Range, uint64_t owner);

    bool firmware_resources(Resource* output, size_t capacity, size_t& count) const;

    size_t count() const {
        return count_;
    }

private:
    struct Entry {
        Space space;
        Range range;
        uint64_t owner;
    };

    Entry entries_[capacity]{};
    size_t count_ = 0;
};

// IRQ-safe, allocation-free admission; no bus transactions under the lock.
bool reserve_ownership(Space, Range, uint64_t owner);
size_t ownership_reservations();
bool firmware_resources(Resource*, size_t capacity, size_t& count);
}
