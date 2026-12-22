// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/pci.hpp>
#include <kernel/device_resources.hpp>

namespace kernel::pci {
// Planner input describes only a provider-owned, quiescent, unassigned subtree.
// Existing firmware assignments are exclusions, never implicit relocation rights.
enum class AllocationSpace : uint8_t { io, memory, prefetch };

struct AllocationBar {
    uint64_t bytes = 0;
    uint8_t index = 0;
    AllocationSpace space = AllocationSpace::memory;
    bool wide = false;
};

struct AllocationNode {
    size_t parent = SIZE_MAX; // Parent precedes child; SIZE_MAX is the root bus.
    uint8_t device = 0, function = 0;
    bool bridge = false;
    AllocationBar bars[6]{};
    size_t count = 0;
};

struct AllocationAperture {
    device::Range range;
    AllocationSpace space;
};

struct AllocationPlacement {
    Address address{};
    device::Range bars[6]{}, windows[3]{}; // BAR slots, then IO/nonprefetch/prefetch.
    uint8_t secondary = 0, subordinate = 0;
};

struct AllocationPlan {
    OwnedArray<AllocationPlacement> nodes;
    size_t count = 0;
};

// Free bus interval is explicit and must have no assigned descendants. IO uses
// 16-bit forwarding; nonprefetch windows use 32-bit forwarding. Prefetch windows
// support 64 bits, but all contained 32-bit BARs must still fit below 4 GiB.
// Failure leaves output.count zero. No configuration or ownership side effects.
bool plan_allocation(uint16_t segment, uint8_t root_bus, uint8_t first_bus, uint8_t last_bus,
                     const AllocationNode*, size_t, const AllocationAperture*, size_t,
                     const AllocationAperture* exclusions, size_t, AllocationPlan&);
// Explicit opt-in reviewed virtual provider, before catalog/resource publication.
bool allocate_boot_resources();
bool claim_boot_allocations();
}
