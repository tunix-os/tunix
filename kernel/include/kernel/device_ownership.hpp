// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_resources.hpp>
#include <kernel/stable_index.hpp>

namespace kernel {
class SpinLock;
}

namespace kernel::device {
// Firmware reservations and device ownership share this control-plane index.
// Owner zero denotes firmware use; nonzero owners are trusted device
// incarnations. Same-owner aliases may overlap. No release is exposed: unmapping
// an AML region does not establish that firmware relinquished the hardware.
class OwnershipLedger {
public:
    // Preallocate the next provenance record outside all ownership/PCI gates.
    bool prepare(size_t index) {
        return entries_.prepare(index);
    }

    bool has_room() const {
        return entries_.find(count_);
    }

    bool reserve(Space, Range, uint64_t owner);
    bool owns(Space, Range, uint64_t owner) const;

    /// Claim one unowned PCI function or transfer its exact firmware reservation.
    /// A broader reservation or another owner's claim still blocks handoff.
    bool take_configuration(uint16_t segment, uint16_t requester, uint64_t owner,
                            bool& from_firmware);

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

    StableIndex<Entry> entries_;
    size_t count_ = 0;
};

// Reservation can fund new storage in thread context. Lookup is allocation-free and IRQ-safe.
bool reserve_ownership(Space, Range, uint64_t owner);
bool owns_resource(Space, Range, uint64_t owner);
// Called through the ACPI PCI access gate, which serializes handle use.
bool take_firmware_configuration(uint16_t segment, uint16_t requester, uint64_t owner,
                                 bool& from_firmware, SpinLock& access_gate);
size_t ownership_reservations();
bool firmware_resources(Resource*, size_t capacity, size_t& count);
}
