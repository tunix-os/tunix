// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace network::runtime {
/** Owner-confined indexed min heap. Commands from other workers must arrive via
 * owner queues: they never directly cancel a callback executing on another CPU.
 * Payloads own callback backing (e.g. PacketPool::Pin). Pop/cancel transfers that
 * ownership before callback execution, so a destructive callback cannot leave a
 * dangling heap node. No allocation and O(log Capacity) insertion/removal.
 */
template <class T, unsigned Capacity> class OwnerTimers {
    static_assert(Capacity > 0);

public:
    struct Ticket {
        unsigned slot{};
        uint64_t generation{};
    };

    OwnerTimers() {
        for (unsigned i = 0; i < Capacity; ++i)
            free_[i] = Capacity - 1 - i;
    }

    OwnerTimers(const OwnerTimers&) = delete;
    OwnerTimers& operator=(const OwnerTimers&) = delete;

    /// Checked absolute monotonic deadline; UINT64_MAX is a valid expiry, never
    /// an inactive sentinel. The consumer uses next()'s boolean for emptiness.
    static bool after(uint64_t now, uint64_t delay, uint64_t& deadline) {
        if (delay > UINT64_MAX - now)
            return false;
        deadline = now + delay;
        return true;
    }

    bool arm(uint64_t deadline, T& value, Ticket& result) {
        if (stopped_ || !free_count_)
            return false;
        const auto slot = free_[--free_count_];
        auto& node = nodes_[slot];
        if (node.generation == UINT64_MAX)
            return false;
        ++node.generation;
        node.deadline = deadline;
        node.value = static_cast<T&&>(value);
        node.position = size_;
        heap_[size_++] = slot;
        up(node.position);
        result = {slot, node.generation};
        return true;
    }

    bool cancel(Ticket ticket, T& value) {
        if (ticket.slot >= Capacity)
            return false;
        auto& node = nodes_[ticket.slot];
        if (node.position == absent || node.generation != ticket.generation)
            return false;
        take(node.position, value);
        return true;
    }

    bool next(uint64_t& deadline) const {
        if (!size_)
            return false;
        deadline = nodes_[heap_[0]].deadline;
        return true;
    }

    bool pop_due(uint64_t now, T& value) {
        if (now < last_now_)
            return false;
        last_now_ = now;
        if (!size_ || nodes_[heap_[0]].deadline > now)
            return false;
        take(0, value);
        return true;
    }

    void stop() {
        stopped_ = true;
    }

    /// After stop, drain callbacks without running them; returned payload owns
    /// the last reference until caller releases it, outside any publication lock.
    bool drain(T& value) {
        if (!stopped_ || !size_)
            return false;
        take(0, value);
        return true;
    }

    unsigned size() const {
        return size_;
    }

private:
    static constexpr unsigned absent = UINT32_MAX;

    struct Node {
        T value{};
        uint64_t deadline{}, generation{};
        unsigned position{absent};
    };

    bool before(unsigned left, unsigned right) const {
        const auto& a = nodes_[heap_[left]];
        const auto& b = nodes_[heap_[right]];
        return a.deadline < b.deadline || (a.deadline == b.deadline && heap_[left] < heap_[right]);
    }

    void swap(unsigned a, unsigned b) {
        const auto slot = heap_[a];
        heap_[a] = heap_[b];
        heap_[b] = slot;
        nodes_[heap_[a]].position = a;
        nodes_[heap_[b]].position = b;
    }

    void up(unsigned position) {
        while (position && before(position, (position - 1) / 2)) {
            const auto parent = (position - 1) / 2;
            swap(position, parent);
            position = parent;
        }
    }

    void down(unsigned position) {
        while (2 * position + 1 < size_) {
            auto child = 2 * position + 1;
            if (child + 1 < size_ && before(child + 1, child))
                ++child;
            if (!before(child, position))
                break;
            swap(position, child);
            position = child;
        }
    }

    void take(unsigned position, T& value) {
        const auto slot = heap_[position];
        value = static_cast<T&&>(nodes_[slot].value);
        --size_;
        if (position != size_) {
            heap_[position] = heap_[size_];
            nodes_[heap_[position]].position = position;
            if (position && before(position, (position - 1) / 2))
                up(position);
            else
                down(position);
        }
        nodes_[slot].position = absent;
        if (nodes_[slot].generation != UINT64_MAX)
            free_[free_count_++] = slot;
    }

    Node nodes_[Capacity]{};
    unsigned heap_[Capacity]{}, free_[Capacity]{};
    unsigned size_{}, free_count_{Capacity};
    uint64_t last_now_{};
    bool stopped_{};
};
}
