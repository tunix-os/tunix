// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/storage_faults.hpp>
#include <kernel/ahci.hpp>
#include <kernel/nvme.hpp>

namespace kernel::block {
bool owns_engine(const iommu::Engine& engine) {
    return ahci::owns_engine(engine) || nvme::owns_engine(engine);
}

bool fault(iommu::Engine& engine, uint16_t requester) {
    // A requester has one owning transport. Unexpected traffic stays fail-stop.
    return ahci::fault(engine, requester) || nvme::fault(engine, requester);
}

void contain(iommu::Engine* engine) {
    ahci::contain(engine);
    nvme::contain(engine);
}
}
