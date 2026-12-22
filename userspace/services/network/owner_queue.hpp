// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace network::runtime {
/** Private SPSC ownership-transfer queue; not the hostile NIC wire ring.
 * Exactly one producer owns push/close, one consumer owns pop. Both must join
 * before destruction. Notifications belong to the existing SharedEvent layer;
 * capture that event before scanning. This class never waits or invokes callbacks.
 * Failed push leaves the caller's object intact; successful push transfers it.
 */
template <class T, size_t Capacity> class OwnerQueue {
    static_assert(Capacity && !(Capacity & (Capacity - 1)));
    static_assert(Capacity <= UINT32_MAX);

public:
    // A nonzero origin allows deterministic cursor-wrap qualification without
    // exposing a reset operation on a live queue.
    explicit OwnerQueue(uint64_t origin = 0) : head_(origin), tail_(origin) {}

    OwnerQueue(const OwnerQueue&) = delete;
    OwnerQueue& operator=(const OwnerQueue&) = delete;

    bool push(T& value) {
        if (__atomic_load_n(&closed_, __ATOMIC_RELAXED))
            return false;
        const auto tail = __atomic_load_n(&tail_, __ATOMIC_RELAXED);
        const auto head = __atomic_load_n(&head_, __ATOMIC_ACQUIRE);
        if (tail - head >= Capacity) {
#if TUNIX_NETWORK_BENCHMARK
            ++pressure_;
#endif
            return false;
        }
#if TUNIX_NETWORK_BENCHMARK
        ++publications_;
        if (tail - head + 1 > peak_)
            peak_ = tail - head + 1;
#endif
        slots_[tail & (Capacity - 1)] = static_cast<T&&>(value);
        __atomic_store_n(&tail_, tail + 1, __ATOMIC_RELEASE);
        return true;
    }

    bool pop(T& value) {
        const auto head = __atomic_load_n(&head_, __ATOMIC_RELAXED);
        if (head == __atomic_load_n(&tail_, __ATOMIC_ACQUIRE))
            return false;
        value = static_cast<T&&>(slots_[head & (Capacity - 1)]);
        __atomic_store_n(&head_, head + 1, __ATOMIC_RELEASE);
        return true;
    }

    /// Consumer-only snapshot. A producer may publish immediately afterward.
    bool empty() const {
        return __atomic_load_n(&head_, __ATOMIC_RELAXED) ==
               __atomic_load_n(&tail_, __ATOMIC_ACQUIRE);
    }

    static constexpr size_t capacity = Capacity;

    /// Producer snapshot for anticipatory funding. The consumer can only free space.
    size_t occupancy() const {
        const auto tail = __atomic_load_n(&tail_, __ATOMIC_RELAXED);
        return tail - __atomic_load_n(&head_, __ATOMIC_ACQUIRE);
    }

    /// Producer-only capacity hint; consumer can only increase this space.
    bool available() const {
        return !__atomic_load_n(&closed_, __ATOMIC_RELAXED) &&
               __atomic_load_n(&tail_, __ATOMIC_RELAXED) -
                       __atomic_load_n(&head_, __ATOMIC_ACQUIRE) <
                   Capacity;
    }

    void close() {
        __atomic_store_n(&closed_, true, __ATOMIC_RELEASE);
    }

    /// Consumer only. Observe closure before tail so the producer's final item
    /// cannot be missed by an earlier empty scan racing with close.
    bool drained() const {
        return __atomic_load_n(&closed_, __ATOMIC_ACQUIRE) &&
               __atomic_load_n(&head_, __ATOMIC_RELAXED) ==
                   __atomic_load_n(&tail_, __ATOMIC_ACQUIRE);
    }

#if TUNIX_NETWORK_BENCHMARK
    // Read only after producer and consumer have joined. Pressure counts failed
    // publications, not necessarily dropped packets (callers may retry).
    struct Statistics {
        uint64_t publications, pressure, peak;
    };

    Statistics statistics() const {
        return {publications_, pressure_, peak_};
    }
#endif

private:
#if TUNIX_NETWORK_BENCHMARK
    uint64_t publications_{}, pressure_{}, peak_{};
#endif
    alignas(64) uint64_t head_;
    alignas(64) uint64_t tail_;
    alignas(64) bool closed_{};
    T slots_[Capacity]{};
};
}
