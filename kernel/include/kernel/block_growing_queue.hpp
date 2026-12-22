// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/block.hpp>
#include <kernel/owned_array.hpp>

namespace kernel::block {
/// Software backlog for serial disk transports. The owning mutex serializes
/// growth and ticket access. Workers may retain a staging buffer across I/O,
/// but must release all references to the movable per-ticket metadata first.
template <class Pending> class GrowingQueue : public InlineQueue {
public:
    explicit GrowingQueue(Geometry geometry) : InlineQueue(geometry) {}

    Pending& operator[](unsigned slot) {
        return pending_[slot];
    }

    bool grow_ordinary() {
        const unsigned old = slots();
        const unsigned next = old > UINT32_MAX / 2 ? UINT32_MAX : old * 2;
        OwnedArray<Slot> records;
        OwnedArray<Pending> requests;
        if (!needs_ordinary_slot() || old == next || !records.allocate(next) ||
            !requests.allocate(next))
            return false;
        if (!grow(records.data, next))
            return false;
        for (unsigned i = 0; i < old; ++i)
            requests[i] = pending_[i];
        records_ = static_cast<OwnedArray<Slot>&&>(records);
        requests_ = static_cast<OwnedArray<Pending>&&>(requests);
        pending_ = requests_.data;
        return true;
    }

    /// The disconnected disk identity survives all of its submitted requests.
    void detach() {
        detach_storage();
        records_.reset();
        requests_.reset();
        pending_ = nullptr;
    }

private:
    Pending initial_[capacity]{};
    Pending* pending_ = initial_;
    OwnedArray<Slot> records_;
    OwnedArray<Pending> requests_;
};
}
