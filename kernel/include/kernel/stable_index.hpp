// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/owned_array.hpp>

namespace kernel {
/** Append-only, directly indexed storage. An index selects a geometric chunk
 * by its highest set bit. Published chunks never move, so pointers to mutable
 * records survive growth and readers need no publication lock. */
template <class T> class StableIndex {
public:
    constexpr StableIndex() = default;
    StableIndex(const StableIndex&) = delete;
    StableIndex& operator=(const StableIndex&) = delete;

    T* find(size_t index) const {
        if (index == SIZE_MAX)
            return nullptr;
        const size_t key = index + 1;
        const unsigned order = sizeof(key) * 8 - 1 - __builtin_clzl(key);
        auto* chunk = __atomic_load_n(&chunks_[order], __ATOMIC_ACQUIRE);
        return chunk ? chunk + (key ^ (size_t{1} << order)) : nullptr;
    }

    // Allocation and loser cleanup run in sleepable context.
    T* prepare(size_t index) {
        if (auto* existing = find(index))
            return existing;
        if (index == SIZE_MAX)
            return nullptr;
        const size_t key = index + 1;
        const unsigned order = sizeof(key) * 8 - 1 - __builtin_clzl(key);
        const size_t length = size_t{1} << order;
        OwnedArray<T> prepared;
        if (!prepared.allocate(length))
            return find(index);
        T* chunk = nullptr;
        if (__atomic_compare_exchange_n(&chunks_[order], &chunk, prepared.data, false,
                                        __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
            chunk = prepared.data;
            prepared.data = nullptr;
            prepared.size = 0;
        }
        return chunk + (key ^ length);
    }

    ~StableIndex() {
        for (unsigned order = 0; order < sizeof(chunks_) / sizeof(*chunks_); ++order) {
            if (!chunks_[order])
                continue;
            OwnedArray<T> storage;
            storage.data = chunks_[order];
            storage.size = size_t{1} << order;
        }
    }

private:
    T* chunks_[sizeof(size_t) * 8]{};
};
}
