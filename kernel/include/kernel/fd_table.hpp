// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::vfs {
struct File;

struct Descriptor {
    File* file = nullptr;
    uint64_t rights = 0;
    bool close_on_exec = false;
    bool reserved = false; ///< Unpublished multi-FD creation; excluded from fork.
};

/// Bitmap-indexed descriptor slots. All access is serialized by Files::lock.
/// Published branches stay stable until final table release.
struct DescriptorLeaf {
    static constexpr unsigned slots_per_leaf = 32;
    static constexpr unsigned span = slots_per_leaf;
    uint32_t used = 0; ///< Includes in-flight reservations.
    uint32_t live = 0; ///< Published descriptions only.
    Descriptor slots[span]{};

    Descriptor* slot(unsigned index) {
        return &slots[index];
    }

    bool full() const {
        return used == UINT32_MAX;
    }

    bool empty() const {
        return !live;
    }

    unsigned find(unsigned first, bool occupied) const {
        const auto bits = (occupied ? live : ~used) & (UINT32_MAX << first);
        return bits ? unsigned(__builtin_ctz(bits)) : span;
    }

    void set(unsigned slot, Descriptor value) {
        const auto bit = uint32_t(1) << slot;
        live = value.file ? live | bit : live & ~bit;
        used = value.file || value.reserved ? used | bit : used & ~bit;
        slots[slot] = value;
    }
};

template <class Child> struct DescriptorBranch {
    static constexpr unsigned fanout = 32;
    static constexpr unsigned span = fanout * Child::span;
    uint32_t used = 0;   ///< Live descriptions in the child subtree.
    uint32_t filled = 0; ///< Every slot in the child subtree unavailable.
    Child* children[fanout]{};

    bool full() const {
        return filled == UINT32_MAX;
    }

    bool empty() const {
        return !used;
    }

    Descriptor* slot(unsigned index) const {
        auto* child = children[index / Child::span];
        return child ? child->slot(index % Child::span) : nullptr;
    }

    unsigned find(unsigned first, bool occupied) const {
        auto candidates = (occupied ? used : ~filled) & (UINT32_MAX << (first / Child::span));
        while (candidates) {
            const auto branch = unsigned(__builtin_ctz(candidates));
            candidates &= candidates - 1;
            auto* child = children[branch];
            const auto start = branch * Child::span;
            const auto offset = first > start ? first - start : 0;
            if (!child)
                return start + offset; // Only possible when searching free slots.
            const auto found = child->find(offset, occupied);
            if (found != Child::span)
                return start + found;
        }
        return span;
    }

    void set(unsigned index, Descriptor value) {
        const unsigned branch = index / Child::span;
        auto& child = *children[branch];
        child.set(index % Child::span, value);
        const auto bit = uint32_t(1) << branch;
        used = child.empty() ? used & ~bit : used | bit;
        filled = child.full() ? filled | bit : filled & ~bit;
    }
};
}
