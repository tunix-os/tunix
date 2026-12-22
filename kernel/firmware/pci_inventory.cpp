// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/dmar_handoff.hpp>
#include "pci_inventory.hpp"

namespace kernel::iommu::dmar {
bool matches_inventory(const pci::Inventory& inventory) {
    if (!inventory.count || inventory.count > inventory.functions.size)
        return false;
    bool gpu = false;
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto* d = profile(inventory.functions[i]);
        if (!d)
            return false;
        if (d->kind == Kind::graphics) {
            if (gpu)
                return false;
            gpu = true;
        }
        for (size_t j = 0; j < i; ++j)
            if (inventory.functions[j].address == inventory.functions[i].address)
                return false;
    }
    return true;
}

}
