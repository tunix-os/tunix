// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "byte_budget.hpp"
#include "owner_queue.hpp"
#include <new>
#include <stdlib.h>

namespace network::runtime {

/** A private SPSC packet lane with an inline ring and funded overflow.
 * Both owners must join before destruction. The producer allocates spill
 * chunks, and the consumer reclaims each exhausted predecessor after seeing
 * the successor's first published record. A failed push retains the item.
 */
template <class T, size_t Records> class GrowingOwnerQueue {
    struct Chunk {
        Chunk* next = nullptr;
        T values[Records]{};
    };

    static_assert(alignof(Chunk) <= alignof(max_align_t));
    OwnerQueue<T, Records> ready_;
    ByteBudget& budget_;
    alignas(64) uint64_t spill_head_ = 0;
    Chunk* reader_ = nullptr;
    size_t read_at_ = 0;
    alignas(64) uint64_t spill_tail_ = 0;
    Chunk* writer_ = nullptr;
    size_t write_at_ = Records;
    Chunk* first_ = nullptr;
    bool closed_ = false;
#if TUNIX_NETWORK_BENCHMARK
    size_t publications_ = 0, pressure_ = 0, peak_ = 0;
#endif

    bool spilled() const {
        return __atomic_load_n(&spill_head_, __ATOMIC_ACQUIRE) !=
               __atomic_load_n(&spill_tail_, __ATOMIC_ACQUIRE);
    }

    bool extend() {
        if (!budget_.charge(sizeof(Chunk)))
            return false;
        auto* storage = malloc(sizeof(Chunk));
        if (!storage) {
            budget_.release(sizeof(Chunk));
            return false;
        }
        auto* chunk = new (storage) Chunk{};
        if (writer_)
            writer_->next = chunk;
        else
            first_ = chunk;
        writer_ = chunk;
        write_at_ = 0;
        return true;
    }

    void dispose(Chunk* chunk) {
        chunk->~Chunk();
        free(chunk);
        budget_.release(sizeof(Chunk));
    }

    bool spill(T& item) {
        if (write_at_ == Records && !extend())
            return false;
        writer_->values[write_at_++] = static_cast<T&&>(item);
        const auto tail = __atomic_load_n(&spill_tail_, __ATOMIC_RELAXED);
        __atomic_store_n(&spill_tail_, tail + 1, __ATOMIC_RELEASE);
        return true;
    }

public:
    static constexpr size_t inline_records = Records;

    explicit GrowingOwnerQueue(ByteBudget& budget) : budget_(budget) {}

    GrowingOwnerQueue(const GrowingOwnerQueue&) = delete;
    GrowingOwnerQueue& operator=(const GrowingOwnerQueue&) = delete;

    ~GrowingOwnerQueue() {
        auto* chunk = reader_ ? reader_ : first_;
        while (chunk) {
            auto* next = chunk->next;
            dispose(chunk);
            chunk = next;
        }
    }

    bool push(T& item) {
        if (__atomic_load_n(&closed_, __ATOMIC_RELAXED))
            return false;
        // After a burst drains, the inline ring serves the normal fast path
        // again. New items cannot bypass an older outstanding spill record.
        const bool pushed = ((!writer_ || !spilled()) && ready_.push(item)) || spill(item);
#if TUNIX_NETWORK_BENCHMARK
        if (pushed) {
            ++publications_;
            const auto used = occupancy();
            if (used > peak_)
                peak_ = used;
        } else {
            ++pressure_;
        }
#endif
        return pushed;
    }

    bool pop(T& item) {
        if (ready_.pop(item))
            return true;
        const auto head = __atomic_load_n(&spill_head_, __ATOMIC_RELAXED);
        if (head == __atomic_load_n(&spill_tail_, __ATOMIC_ACQUIRE))
            return false;
        // A new burst may have refilled the inline ring after the first pop.
        // Its writes precede the spill publication we just acquired.
        if (ready_.pop(item))
            return true;
        if (!reader_)
            reader_ = first_;
        if (read_at_ == Records) {
            auto* exhausted = reader_;
            reader_ = exhausted->next;
            read_at_ = 0;
            dispose(exhausted);
        }
        item = static_cast<T&&>(reader_->values[read_at_++]);
        __atomic_store_n(&spill_head_, head + 1, __ATOMIC_RELEASE);
        return true;
    }

    bool empty() const {
        // Acquire the spill publication before examining the earlier ring.
        return !spilled() && ready_.empty();
    }

    size_t occupancy() const {
        const auto tail = __atomic_load_n(&spill_tail_, __ATOMIC_RELAXED);
        return (tail - __atomic_load_n(&spill_head_, __ATOMIC_ACQUIRE)) + ready_.occupancy();
    }

    bool available() const {
        return !__atomic_load_n(&closed_, __ATOMIC_RELAXED) &&
               (((!writer_ || !spilled()) && ready_.available()) || write_at_ < Records ||
                budget_.available(sizeof(Chunk)));
    }

    void close() {
        __atomic_store_n(&closed_, true, __ATOMIC_RELEASE);
    }

    bool drained() const {
        return __atomic_load_n(&closed_, __ATOMIC_ACQUIRE) && empty();
    }

#if TUNIX_NETWORK_BENCHMARK
    using Statistics = typename OwnerQueue<T, Records>::Statistics;

    Statistics statistics() const {
        return {publications_, pressure_, peak_};
    }
#endif
};
}
