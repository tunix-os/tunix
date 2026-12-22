// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/pci_allocation.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel::pci;
using kernel::device::Range;

int main() {
    AllocationNode nodes[4]{};
    nodes[0].bridge = true;
    nodes[0].device = 3;
    nodes[1].parent = 0;
    nodes[1].bridge = true;
    nodes[2].parent = 1;
    nodes[2].device = 1;
    nodes[2].count = 3;
    nodes[2].bars[0] = {0x100000, 0, AllocationSpace::memory, false};
    nodes[2].bars[1] = {0x200000000, 2, AllocationSpace::prefetch, true};
    nodes[2].bars[2] = {32, 4, AllocationSpace::io, false};
    nodes[3].device = 4;
    nodes[3].count = 1;
    nodes[3].bars[0] = {0x2000, 0, AllocationSpace::memory, false};
    AllocationAperture apertures[]{{{0x1000, 0x10000}, AllocationSpace::io},
                                   {{0x40000000, 0x50000000}, AllocationSpace::memory},
                                   {{0x100000000, 0x800000000}, AllocationSpace::prefetch}};
    AllocationAperture exclusions[]{{{0x40000000, 0x40100000}, AllocationSpace::prefetch}};
    AllocationPlan out;
    auto plan = [&] {
        return plan_allocation(7, 0, 1, 15, nodes, 4, apertures, 3, exclusions, 1, out);
    };
    assert(plan() && out.count == 4);
    assert(out.nodes[0].address.segment == 7 && out.nodes[0].secondary == 1 &&
           out.nodes[0].subordinate == 2);
    assert(out.nodes[1].address.bus == 1 && out.nodes[1].secondary == 2);
    assert(out.nodes[2].address.bus == 2);
    for (unsigned b = 0; b < nodes[2].count; ++b) {
        const auto& bar = nodes[2].bars[b];
        const auto range = out.nodes[2].bars[bar.index];
        assert(range.end - range.begin == bar.bytes && !(range.begin & (bar.bytes - 1)));
        for (unsigned bridge = 0; bridge < 2; ++bridge) {
            const auto window = out.nodes[bridge].windows[unsigned(bar.space)];
            assert(window.begin <= range.begin && window.end >= range.end);
        }
    }
    assert(out.nodes[2].bars[2].begin >= 0x100000000);
    assert(!out.nodes[2].bars[0].overlaps(exclusions[0].range));
    assert(!out.nodes[3].bars[0].overlaps(out.nodes[0].windows[1]));
    nodes[2].bars[1].wide = false;
    assert(!plan() && out.count == 0); // Cannot truncate a 64-bit-sized BAR.
    nodes[2].bars[1].wide = true;
    nodes[2].bars[2].index = 3;
    assert(!plan()); // Upper half of BAR2 is occupied.
    nodes[2].bars[2].index = 4;
    assert(!plan_allocation(0, 0, 1, 1, nodes, 4, apertures, 3, nullptr, 0, out));
    nodes[1].parent = 1;
    assert(!plan());
    nodes[1].parent = 0;
    const auto saved = nodes[3];
    nodes[3] = nodes[0];
    assert(!plan());
    nodes[3] = saved;
    nodes[2].bars[0].bytes = 0x180000;
    assert(!plan());
    nodes[2].bars[0].bytes = 0x100000;
    apertures[2].range = {UINT64_MAX - 4095, UINT64_MAX};
    assert(!plan());
    // Reopening a subtree would overlap a sibling bridge's bus interval.
    nodes[1] = {};
    nodes[1].bridge = true;
    nodes[1].device = 4;
    nodes[2] = {};
    nodes[2].bridge = true;
    nodes[2].parent = 0;
    assert(!plan_allocation(0, 0, 1, 15, nodes, 3, apertures, 3, nullptr, 0, out));
    AllocationNode dense[80]{};
    AllocationAperture many_windows[65]{}, many_exclusions[257]{};
    for (unsigned i = 0; i < 80; ++i) {
        dense[i].device = i / 8;
        dense[i].function = i % 8;
    }
    for (auto& window : many_windows)
        window = apertures[0];
    for (auto& excluded : many_exclusions)
        excluded = exclusions[0];
    assert(plan_allocation(0, 0, 1, 15, dense, 80, many_windows, 65, many_exclusions, 257, out));
    assert(out.count == 80);
    puts("PCI allocation alignment, containment, exclusions, width and topology passed");
}
