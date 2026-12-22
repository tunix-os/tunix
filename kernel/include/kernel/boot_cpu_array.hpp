// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/owned_array.hpp>

namespace kernel {
/// Permanent CPU-indexed shards for subsystems needed before heap or MADT setup.
/// BSP references remain stable while AP backing is prepared before the first SIPI.
template <class T> class BootCpuArray {
public:
    bool prepare(size_t aps) {
        return !aps || secondary_.allocate(aps);
    }

    size_t size() const {
        return secondary_.size + 1;
    }

    T& operator[](size_t cpu) {
        return cpu ? secondary_[cpu - 1] : boot_;
    }

private:
    T boot_{};
    OwnedArray<T> secondary_;
};
}
