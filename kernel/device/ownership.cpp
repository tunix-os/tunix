// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_ownership.hpp>
#include <kernel/wait.hpp>

namespace kernel::device {
namespace {
constinit OwnershipLedger ledger;
SpinLock lock;

// The caller supplies any outer serialization needed by the operation. Allocate
// after releasing both gates; a different writer can claim the slot meanwhile.
template <class Try> bool admit(Try attempt) {
    for (;;) {
        size_t needed = SIZE_MAX;
        if (attempt(needed))
            return true;
        if (needed == SIZE_MAX || !ledger.prepare(needed))
            return false;
    }
}

template <class Edit> bool update(size_t& needed, Edit edit) {
    LockedIrq guard(lock);
    if (edit())
        return true;
    if (!ledger.has_room())
        needed = ledger.count();
    return false;
}
}

bool reserve_ownership(Space space, Range range, uint64_t owner) {
    return admit([&](size_t& needed) {
        return update(needed, [&] { return ledger.reserve(space, range, owner); });
    });
}

bool owns_resource(Space space, Range range, uint64_t owner) {
    LockedIrq guard(lock);
    return ledger.owns(space, range, owner);
}

bool take_firmware_configuration(uint16_t segment, uint16_t requester, uint64_t owner,
                                 bool& from_firmware, SpinLock& access_gate) {
    return admit([&](size_t& needed) {
        LockedIrq guard(access_gate);
        return update(needed, [&] {
            return ledger.take_configuration(segment, requester, owner, from_firmware);
        });
    });
}

bool firmware_resources(Resource* output, size_t capacity, size_t& count) {
    LockedIrq guard(lock);
    return ledger.firmware_resources(output, capacity, count);
}

size_t ownership_reservations() {
    LockedIrq guard(lock);
    return ledger.count();
}
}
