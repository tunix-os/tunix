// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <kernel/iommu_scope.hpp>
#include <kernel/owned_array.hpp>

namespace kernel::iommu {
struct TablePage {
    uint64_t physical = 0;
    uint64_t* words = nullptr;
};

struct TableAllocator {
    void* context;
    // Success transfers one exclusive page to the builder; failure transfers none.
    bool (*allocate)(void*, TablePage&);
};

// Builds private legacy VT-d second-level identity tables, not a DMA grant.
// The owning provider must prove reserved backing and requester/group ownership.
// No hardware publication occurs here. The caller owns every returned page even
// on failure, and must publish/cache-flush all pages before installing the root.
class ReservedTables {
public:
    bool build(TableAllocator, const ReservedMemory*, size_t count, unsigned levels);

    uint64_t root() const {
        return complete_ ? pages_[0].physical : 0;
    }

    size_t count() const {
        return count_;
    }

    const TablePage* page(size_t i) const {
        return i < count_ ? &pages_[i] : nullptr;
    }

private:
    OwnedArray<TablePage> pages_;
    size_t count_ = 0;
    bool attempted_ = false, complete_ = false;
    TablePage* allocate(TableAllocator, const ReservedMemory*, size_t, uint64_t address_limit);
    TablePage* find(uint64_t physical);
};
}
