// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/heap.hpp>
#include <new>

namespace kernel {
/** Bounded, append-only storage for address-stable records.
 *
 * Call prepare outside locks and publish under the caller's index lock. Record
 * admission and reuse still require that lock. Published segments never move or
 * disappear: lock-free observers may enumerate storage, but must separately
 * synchronize record fields. Capacity is release-published after construction.
 * Long-lived broker pools retain their high-water backing; reclaim() requires
 * complete quiescence and is intended for scoped owners and tests.
 */
template <class T, unsigned Chunk, unsigned Maximum> class SegmentedSlots {
    static_assert(Chunk && Maximum && Maximum % Chunk == 0);
    T initial_[Chunk]{};
    T* segments_[Maximum / Chunk]{initial_};
    unsigned size_ = Chunk;

public:
    static constexpr unsigned maximum = Maximum, chunk = Chunk;

    unsigned size() const {
        return __atomic_load_n(&size_, __ATOMIC_ACQUIRE);
    }

    T& operator[](unsigned index) {
        return segments_[index / Chunk][index % Chunk];
    }

    static T* prepare() {
        auto* result = static_cast<T*>(memory::allocate(sizeof(T) * Chunk, alignof(T)));
        if (result)
            for (unsigned i = 0; i < Chunk; ++i)
                new (result + i) T{};
        return result;
    }

    static void discard(T* segment) {
        if (segment) {
            for (unsigned i = 0; i < Chunk; ++i)
                segment[i].~T();
            memory::deallocate(segment);
        }
    }

    /// Caller serializes publication. Ownership transfers only on success.
    bool publish(T* segment) {
        const auto current = size();
        if (!segment || current == Maximum)
            return false;
        segments_[current / Chunk] = segment;
        __atomic_store_n(&size_, current + Chunk, __ATOMIC_RELEASE);
        return true;
    }

    void reclaim() {
        for (unsigned i = Chunk; i < size(); i += Chunk)
            discard(segments_[i / Chunk]);
        __atomic_store_n(&size_, Chunk, __ATOMIC_RELEASE);
    }

    struct Iterator {
        SegmentedSlots* storage;
        unsigned index;

        T& operator*() const {
            return (*storage)[index];
        }

        Iterator& operator++() {
            ++index;
            return *this;
        }

        bool operator!=(const Iterator& other) const {
            return index != other.index;
        }
    };

    Iterator begin() {
        return {this, 0};
    }

    Iterator end() {
        return {this, size()};
    }
};
}
