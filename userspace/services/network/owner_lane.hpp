// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "owner_queue.hpp"

namespace network::runtime {
/** One admitted producer and one owner. Each accepted request reserves a slot
 * until its terminal result is collected, so completion cannot overrun its queue.
 * Private trusted runtime only; N2 must validate NIC wire input separately.
 */
template <class T, unsigned Capacity> class OwnerLane {
public:
    struct Record {
        T value{};
        unsigned slot{};
        uint64_t generation{};
    };

    OwnerLane() {
        for (unsigned i = 0; i < Capacity; ++i)
            free_[i] = Capacity - i - 1;
    }

    OwnerLane(const OwnerLane&) = delete;
    OwnerLane& operator=(const OwnerLane&) = delete;

    /// Producer only; failure leaves value owned by the caller.
    bool submit(T& value) {
        if (closed_ || !free_count_)
            return false;
        const auto slot = free_[--free_count_];
        if (generations_[slot] == UINT64_MAX)
            return false;
        Record record{static_cast<T&&>(value), slot, ++generations_[slot]};
        if (!input_.push(record)) {
            value = static_cast<T&&>(record.value);
            free_[free_count_++] = slot;
            return false;
        }
        return true;
    }

    /// Owner only. Multiple records may be claimed and finish out of order.
    bool claim(Record& record) {
        if (!input_.pop(record))
            return false;
        active_[record.slot] = record.generation;
        ++claimed_;
        return true;
    }

    bool complete(Record& record) {
        if (record.slot >= Capacity || !record.generation ||
            active_[record.slot] != record.generation)
            return false;
        const auto slot = record.slot;
        if (!output_.push(record))
            return false;
        active_[slot] = 0;
        --claimed_;
        return true;
    }

    /// Producer only. Returning result credit is independent of payload lifetime:
    /// caller may keep the moved-out packet pin after the lane accepts new work.
    bool collect(T& value) {
        Record record;
        if (!output_.pop(record))
            return false;
        value = static_cast<T&&>(record.value);
        free_[free_count_++] = record.slot;
        return true;
    }

    void close() {
        closed_ = true;
        input_.close();
    }

    /// Owner publishes terminal closure only after all accepted work is completed.
    bool finish() {
        if (!input_.drained() || claimed_)
            return false;
        output_.close();
        return true;
    }

    bool drained() const {
        return output_.drained();
    }

    unsigned credits() const {
        return free_count_;
    } // Producer only.
private:
    OwnerQueue<Record, Capacity> input_, output_;
    unsigned free_[Capacity]{}, free_count_{Capacity};
    uint64_t generations_[Capacity]{};
    bool closed_{};
    uint64_t active_[Capacity]{}; // Owner-only ledger rejects duplicate completions.
    unsigned claimed_{};
};
}
