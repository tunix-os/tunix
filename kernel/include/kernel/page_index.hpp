// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/heap.hpp>
#include <new>
#include <stdint.h>

namespace kernel::cache {
/**
 * Sparse page-number index for logical residency and physical sector owners.
 * Like Linux XArray, a node selects six bits of the page index. A lone item
 * needs no allocation, even at a large offset. We compress unary paths, so
 * inserting one page can split at most one branch of the tree.
 *
 * The owning domain serializes changes. Readers need its gate or the alias
 * lock for the entire lookup. Items supply a stable index_key() and stay alive
 * through removal. The index owns branches, never the indexed items.
 */
template <typename T> class PageIndex {
    static constexpr unsigned shift_bits = 6;
    static constexpr unsigned fanout = 1u << shift_bits;
    using Link = uintptr_t; // Low bit selects a branch. Item pointers are aligned.

    struct Branch {
        uint64_t sample; // Only the prefix above this digit participates in matching.
        uint64_t occupied;
        unsigned shift;
        Link slots[fanout];

        unsigned digit(uint64_t key) const {
            return (key >> shift) & (fanout - 1);
        }

        bool contains(uint64_t key) const {
            return ((sample ^ key) >> shift) < fanout;
        }
    };

    Link root_ = 0;

    static Branch* branch(Link link) {
        return reinterpret_cast<Branch*>(link - 1);
    }

    static T* item(Link link) {
        return reinterpret_cast<T*>(link);
    }

public:
    /// Consecutive keys sharing the lowest radix digit.
    static constexpr unsigned leaf_pages = fanout;

    /// Maximum branch storage a single insertion can require, for caller accounting.
    static constexpr size_t branch_bytes = sizeof(Branch);

    PageIndex() = default;
    PageIndex(const PageIndex&) = delete;
    PageIndex& operator=(const PageIndex&) = delete;

    /// Caller-owned branch pool. Allocate and retire in thread context, outside
    /// IRQ-disabled regions. Rollback can remove any number of nodes unaided.
    class Changes {
        friend class PageIndex;
        Branch* free_ = nullptr;

        void put(Branch* b) {
            b->slots[0] = reinterpret_cast<Link>(free_);
            free_ = b;
        }

        Branch* take() {
            auto* b = free_;
            free_ = reinterpret_cast<Branch*>(b->slots[0]);
            return b;
        }

    public:
        Changes() = default;
        Changes(const Changes&) = delete;
        Changes& operator=(const Changes&) = delete;

        ~Changes() {
            while (free_)
                memory::deallocate(take());
        }

        /// True if a split can be serviced without entering the allocator.
        bool available() const {
            return free_ != nullptr;
        }

        /// Prepay a single insertion. False leaves the tree unchanged.
        bool prepare() {
            if (!free_) {
                void* bytes = memory::allocate(sizeof(Branch), alignof(Branch));
                if (!bytes)
                    return false;
                put(new (bytes) Branch);
            }
            return true;
        }
    };

    bool empty() const {
        return !root_;
    }

    /// Exact lookup. A compressed leaf may have a different index.
    /// For a pending insert, request the split hint under the same lock.
    /// A miss ending in a vacant slot needs no memory. A divergent prefix
    /// or a different leaf will split exactly once.
    T* find(uint64_t key, bool* split = nullptr) const {
        auto link = root_;
        while (link & 1) {
            auto* b = branch(link);
            // Ordinary reads defer prefix checks to the final leaf.
            if (split && !b->contains(key)) {
                *split = true;
                return nullptr;
            }
            link = b->slots[b->digit(key)];
        }
        auto* result = item(link);
        const bool match = result && result->index_key() == key;
        if (split)
            *split = result && !match;
        return match ? result : nullptr;
    }

    enum class Result { inserted, exists, need_branch };

    /// No allocation. On need_branch, drop any spinlock, prepare and retry.
    Result insert(T& value, Changes& changes) {
        static_assert(alignof(T) >= 2);
        const auto key = value.index_key();
        auto* slot = &root_;
        Branch* parent = nullptr;
        while (*slot & 1) {
            auto* b = branch(*slot);
            if (!b->contains(key))
                break;
            parent = b;
            slot = &b->slots[b->digit(key)];
        }
        if (!*slot) {
            if (parent)
                parent->occupied |= uint64_t(1) << parent->digit(key);
            *slot = reinterpret_cast<Link>(&value);
            return Result::inserted;
        }

        const auto previous = (*slot & 1) ? branch(*slot)->sample : item(*slot)->index_key();
        const auto different = previous ^ key;
        if (!different)
            return Result::exists;
        if (!changes.free_)
            return Result::need_branch;
        auto* b = changes.take();
        // Highest different radix digit. A top digit uses just four bits.
        const auto high = 63u - unsigned(__builtin_clzll(different));
        b->shift = high - high % shift_bits;
        b->sample = key;
        const auto left = b->digit(previous), right = b->digit(key);
        __builtin_memset(b->slots, 0, sizeof(b->slots));
        b->slots[left] = *slot;
        b->slots[right] = reinterpret_cast<Link>(&value);
        b->occupied = (uint64_t(1) << left) | (uint64_t(1) << right);
        *slot = reinterpret_cast<Link>(b) | 1;
        return Result::inserted;
    }

    /// Replace the exact object at its key, or erase if replacement is null.
    /// False indicates stale ownership and never disturbs a newer occupant.
    bool replace(T& value, T* replacement, Changes& changes) {
        const auto key = value.index_key();
        if (replacement && replacement->index_key() != key)
            return false;
        auto* slot = &root_;
        Link* parent = nullptr;
        while (*slot & 1) {
            parent = slot;
            auto* b = branch(*slot);
            slot = &b->slots[b->digit(key)];
        }
        if (item(*slot) != &value)
            return false;
        *slot = reinterpret_cast<Link>(replacement);
        if (!replacement && parent) {
            auto* b = branch(*parent);
            b->occupied &= ~(uint64_t(1) << b->digit(key));
            // Every published branch had at least two children. Folding
            // this one never changes the number of slots in its parent.
            if (!(b->occupied & (b->occupied - 1))) {
                *parent = b->slots[__builtin_ctzll(b->occupied)];
                changes.put(b);
            }
        }
        return true;
    }
};
}
